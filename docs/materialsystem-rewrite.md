# A2: our own materialsystem.dll

Design for a drop-in replacement of GMod x64's `bin\win64\materialsystem.dll` (1,121,968 bytes). Same file name, same
interfaces, same slot numbers; a different inside. The code standard is `CODING_STANDARD.md`; it applies to everything below.

Sources: `docs/gmod-materialsystem.md` (the stock DLL: interfaces, slots, queued context; cited as **MS** below),
`docs/shaderapi-d3d12.md` and `gthruster64/native/sa12/gmod-*.md` (our shader API, A1, done), `docs/gmod-datacache.md`,
`docs/gmod-filesystem.md`, `gthruster64/native/core/g64core.h`, `qms.h`, `matcache.h`, `texstream.h`, the public SDK headers in
`sdk2013/mp/src/public/materialsystem` and the stdshader sources. Labels: **observed** (read from a binary or header),
**inferred** (concluded, reason given), **unknown** (section 9).

There is no `cmaterialsystem.cpp` in `sdk2013/mp/src/materialsystem` (only `shaderapidx9` and `stdshaders`). The stock behaviour
is known from the public headers, from MS, and from the stock binary through REA and the conformance traces (section 7).
Where this document says "the stock DLL does X" without a label, the source is MS.

## 0. Goals and how this design serves them

| Goal | What in this design delivers it |
|---|---|
| Average FPS and 1% / 0.1% lows at least 2x stock | Render thread built in (4.3); no `ThreadAcquire` stalls (stock queued mode stops the render thread for every material precache); redundant-state removal on the recording side (5.2); hash-table lookups (3.2); snapshot reuse (3.6) |
| No frame over 50 ms after load | No synchronous file read or decode in a frame (6); budgets on every game-thread step (4.6); sync points listed and counted (4.7) |
| Game thread never waits at EndFrame unless 2 frames ahead | Three frame buffers, lead counter (4.4) |
| Streaming materials and textures | Job pipeline with stand-ins (6) |
| Hash-table name lookup | One open-addressing table per kind (3.2) |

The game's own frame limiter today is the game thread. The stock DLL ships queued rendering switched off (`qms.h`: the GMod
switch at `[E5818]` forces mode 0; the existing `render_thread` option flips it; the 13 Dec capture showed no queue thread at all).
We do not flip a switch in a 1.1 MB binary; we own the whole path and make the render thread the only mode.

## 1. Scope: what we serve and who calls it

### 1.1 Exports and interfaces

Exports (MS 1): `CreateInterface`, and the data export `cvar` (a tier1 `ICvar*` cell; the engine writes it). Nothing else.

| # | Interface string | Object | Slots (GMod) | Callers |
|---|---|---|---|---|
| 1 | `VMaterialSystem080` | `MaterialSystem` (+ `IShaderUtil` subobject at +0x10) | IMaterialSystem 129 (0..128), then 17 `IMaterialSystemInternal` (129..145), our own after | engine.dll (7 sites), client.dll (2), studiorender, vguimatsurface, GameUI, vgui2, datacache, shaderapi (A1, via `VShaderUtil001`), stdshaders (through `IShaderSystem`) |
| 2 | `MaterialSystemHardwareConfig012` | forwards to A1's `IHardwareConfigInternal` (74 slots) | 74 | engine, client, studiorender, vguimatsurface, both shader DLLs |
| 3 | `VMaterialSystemConfig002` | plain `MaterialSystem_Config_t`, 0x7C bytes, no vtable | n/a | both shader DLLs |
| 4 | `VMaterialSystemStub001` | `StubMaterialSystem` | 129 + `SetRealMaterialSystem` at 129 | client.dll only |
| 5 | `ShaderSystem002` | `ShaderSystem` | `IShaderSystem` 7 | stdshader_dx9.dll, game_shader_generic_garrysmod.dll |
| 6 | `ShaderDLL004` | `ShaderDll` | `IShaderDLL` 6 (+2 class thunks) | us (we load the shader DLLs and ask each for it) |
| 7 | `COLORCORRECTION_VERSION_1` | `ColorCorrectionSystem` | 29 | engine, client, shaderapi (A1 resolves it), studiorender, vguimatsurface |
| 8 | `VEngineCvar004` | returns the `ICvar*` the engine gave us | n/a | all (a lookup answered, never created) |
| - | `VShaderUtil001` | offered through the factory callback we give A1, not through `CreateInterface` | 36 | shaderapi12 |
| - | `G64MaterialSystem001` | **ours**, section 3.9: prefetch and statistics for our other replacement DLLs; unknown to stock DLLs | n/a | A3, B2, the in-game module |

Interfaces we **request** as a client (MS 2 notes): `VFileSystem022`, `QueuedLoaderVersion004`, `InputSystemVersion001`,
`NetworkSystemVersion001`, `VProcessUtils001`, `VMDLLIB001`, `DebugTextureInfo001`, `VBAllocTracker001`, `VEngineCvar004`, plus from
the shader API factory `ShaderDeviceMgr001`, `MaterialSystemHardwareConfig012`, `ShaderApi030`, `ShaderDevice001`, `ShaderShadow010`.
`InputSystemVersion001`, `NetworkSystemVersion001`, `VProcessUtils001` and `VMDLLIB001` have code references in the stock DLL but
no known use that a game session reaches (Hammer, VMPI and the editor paths, inferred from the names). We ask for none of them;
section 9 lists the check.

The stock DLL imports only KERNEL32, tier0 and vstdlib (MS 2). So do we: `g64core.dll` is loaded by full path
(`GetModuleHandle` first, `LoadLibraryExW` with the path of `gthruster64-ingame.dll` otherwise), as the other replacements do.

### 1.2 What each caller DLL uses (observed from MS 9, refined by the traces of phase 1)

- **engine.dll**: the whole IMaterialSystem (frame control `BeginFrame/EndFrame/SwapBuffers`, config, mode change, lightmaps 88-101,
  `FindMaterial`, `CreateRenderTarget*`), the GMod-only slots 122, 124, 125, 128, `IMatRenderContext` for world drawing, the
  hardware config, colour correction. It calls `FindMaterial` through slot 71, `FindMaterialEx` is mostly for the loading code.
- **client.dll**: `FindMaterial`, `CreateMaterial` (KeyValues), `FindTexture`, `CreateProceduralTexture`, `CreateTextureFromBits` (slots
  126/127), render target creation, the whole render context (every `render.*` Lua function ends in it), the stub (it keeps a pointer
  to `VMaterialSystemStub001` and calls through the stub's forwarding table).
- **studiorender.dll (A3)**: render context `Bind`, `GetDynamicMesh`, `CreateStaticMesh`, `DrawModel` batches 141-144, lights (`SetLight`,
  `SetAmbientLightCube`, `SetFlashlightState`), morph (`CMorphMgr`, 17 slots), `GetCallQueue`, `FindMaterial` for model
  materials.
- **vguimatsurface.dll**: `GetDynamicMesh`, `Bind`, `DrawScreenSpaceRectangle`, texture creation (`CreateTextureFromBits`, procedural
  regenerators for fonts and HTML), `CMatRenderContextPtr` begin/end pairs.
- **datacache.dll (B2)**: `AddReleaseFunc/AddRestoreFunc`, `FindMaterial(name, "Model textures")` on model load (MS/datacache 6F458).
- **stdshader_dx9.dll and game_shader_generic_garrysmod.dll**: `IShaderSystem` (7), `IShaderInit` (we implement it), `IMaterialVar`, the
  hardware config, `MaterialSystem_Config_t`, `IShaderUtil` (through A1), and the internal render-context slots 199-228 (MS 10.3).
- **shaderapi12 (A1)**: `IShaderUtil` (36 slots, called through the cell we hand it) and `IMaterialSystem` slot 98 `GetRenderContext`
  plus `IMaterialSystemInternal` slots; A1 calls into us on whatever thread it executes the draw on.

The per-slot caller list is **unknown** until phase 1 (MS 9 lists leads only). Phase 1 turns it into a table that this document
does not pretend to have.

## 2. Reference material and what we copy

Headers: GMod-layout copies of the interface headers live in `sa12/gmod/` (four so far). A2 adds `IMaterialSystem` (V080 minus
`CreateRenderContext/SetRenderContext`, plus the GMod-only slots), `IMatRenderContext` (no `IRefCounted`, 199 slots), `ITexture` (30),
`IMaterial` (58, `gmod-material.md`), `IMaterialVar` (31) and `IMaterialSystemInternal`/`IMatRenderContextInternal` in
`native/ms/gmod/`. Each header ends with `static_assert`s on its vtable size; a `ms12test` compiles the headers with
`/d1reportSingleClassLayout`-style checks like `sa12/layout.cpp` and compares the slot numbers against MS section 4-6.

Not copied: Valve's `CMaterialSystem` source is not in the tree. We write our own classes against the interfaces and the stock
behaviour. The shader side (`stdshaders`, `shaderlib`) is source we can read, which fixes what `IShader` and `IShaderInit` require.

## 3. Architecture

### 3.1 Modules and files

New directory `gthruster64/native/ms/` (the DLL is one target in `native.vcxproj`, `ms.vcxproj`; `core/g64core.h` is the only shared
header). One file per responsibility, no file above ~2,500 lines.

| Module | Files | Responsibility |
|---|---|---|
| Entry and factories | `ms_main.cpp`, `ms_factory.cpp` | `CreateInterface`, the `InterfaceReg` list, `cvar` export, factory callback for A1, `DllMain` (no work in it) |
| Interface layouts | `gmod/*.h` | GMod-layout headers and layout asserts |
| System object | `system.cpp`, `system_config.cpp`, `system_modes.cpp` | `MaterialSystem`: Connect/Init, config, adapters and modes (forwarders to A1), release/restore callbacks, frame control |
| Names | `names.h`, `names.cpp` | the normalised-name hash, interned name arena, the lookup tables of 3.2 |
| VMT | `vmt_parse.cpp`, `vmt_patch.cpp`, `vmt_keyvalues.cpp` | our parser, `patch`/`include`/`insert`/`replace`, bridge to `KeyValues` |
| Materials | `material.cpp`, `material_vars.cpp`, `material_proxies.cpp`, `material_dict.cpp` | `Material`, `MaterialVar`, proxy runtime, the dictionary, error and dummy materials |
| Shader binding | `shader_dll.cpp`, `shader_system.cpp`, `shader_init.cpp`, `snapshot.cpp` | `ShaderDll`, `ShaderSystem`, `IShaderInit`, snapshots and the shader entry lock (3.6) |
| VTF | `vtf_read.cpp`, `vtf_decode.cpp`, `vtf_formats.h` | our reader: header, resources, mip layout, decode and convert |
| Textures | `texture.cpp`, `texture_manager.cpp`, `texture_stream.cpp`, `texture_special.cpp` | `Texture` (30-slot `ITexture`), manager, streaming, render targets, procedural and bits regenerators |
| Recording | `cmd_stream.h`, `cmd_record.cpp`, `cmd_exec.cpp`, `frame_pipeline.cpp`, `mesh_arena.cpp` | commands, frame buffers, the render thread, dynamic and static meshes |
| Render context | `context_front.cpp`, `context_back.cpp` | the game-thread `IMatRenderContext` (199 slots) and the executor |
| Lightmaps | `lightmaps.cpp` | allocation, sort ids, page upload, dynamic lightmaps |
| Colour correction, morph | `colorcorrect.cpp`, `morph.cpp` | `COLORCORRECTION_VERSION_1`, `CMorphMgr` |
| Stub and extension | `stub.cpp`, `ext_interface.cpp` | `VMaterialSystemStub001`, `G64MaterialSystem001` |
| Console | `cvars.cpp` | every ConVar and ConCommand the stock DLL registers (3.10) |

Tests: `ms12test.cpp` (layouts, parser, VTF, conformance), `ms_stress.cpp` (threads), built by `build-tests.cmd`.

### 3.2 Ownership, lifetimes, names

Three object classes, each owned by exactly one thread (the rule that removes the stock DLL's locks):

- **Front objects**, owned by the game thread: `Material`, `MaterialVar`, `Texture` (the `ITexture*` the game holds), the dictionaries,
  the front render context. Every pointer the game ever sees is a front object. Reference counts are plain integers; they are
  changed on the game thread only. A call from another thread (the loader, VGUI helper threads) takes `Lock()`, which is the stock
  meaning of slots 102/103: wait for the render thread to drain, then own the system until `Unlock()` (4.7).
- **Back objects**, owned by the render thread: A1 resources, bound-state caches, per-material per-pass context data
  (`CBasePerMaterialContextData`), snapshots in use. Nothing on the game thread dereferences one.
- **Shared immutable data**: a `VarBlock` (the vars of one material at one bind, 3.5), a mesh arena page, a decoded mip. Written
  before publication, never changed after, freed by epoch.

Freeing: each front object has `lastUseFrame` (relaxed store at record time, one store per bind, no atomic increment). When its
reference count reaches zero the object goes on the destruction list of the current frame; the list is drained when the render
thread has completed that frame (`completedFrame >= lastUseFrame`). This replaces a refcount on every command.

**Names.** One `NameTable` per kind (materials, textures). Key: 64-bit hash of the normalised name (lower case, `\` to `/`, extension
stripped, as `matcache.h` records the stock steps) computed by one pass over the bytes, 8 at a time (a multiply-xor hash, about
the speed of memcpy for names under 64 bytes; no external dependency). Entries are open addressing, 16 bytes (`hash`, `index`),
the full normalised name is stored in an append-only name arena and compared on a hash hit, so a collision costs one compare and
never a wrong result. The flag "manually created" is part of the key as in the stock tree. Cost target: under 100 ns for a
hit, no allocation and no lock on the game thread. Worker threads (the texture jobs) read the texture table through a
seqlock-style generation counter: a reader retries when the table was resized mid-read; inserts happen on the game thread only
(a worker that wants a texture that does not exist posts a request, it does not insert). `FindMaterialEx` keeps the stock
signature and results (error material, `complain`, texture-group filter, the missing-material list slots 122/124/125).

### 3.3 Threads

| Thread | Created by | Runs | Never does |
|---|---|---|---|
| Game thread | the engine | all front objects, proxies, recording, the front context, FindMaterial, parse, `Precache` of materials (budgeted) | file reads of textures, VTF decode, GPU waits except 4.7 |
| Render thread (`MatRender`) | `Connect` | executes frame buffers against A1, **all shader DLL code** (3.6), snapshots, A1 `BeginFrame/EndFrame/Present`, service mailbox | anything that blocks on the game thread except the empty-queue wait |
| Job workers | `g64core.dll` (`Workers()` = processors - 2) | `.vmt` read for prefetch, VTF read, decode, convert, mip build, lightmap float-to-RGBA conversion | touching a front object other than their own request, calling shader code, calling A1 except the thread-safe upload entry (6.5) |
| A1 command-stream and emitter threads | A1 | build and record D3D12 lists | unchanged by this design |

The render thread is a dedicated thread, not a job worker (a long streaming job must not delay a frame). It is named through
`ProfNameThread("MatRender")`. Priority mapping of the job scheduler: `G64_FRAME` for a job the game thread may have to wait for in
the same frame (a texture header, a stand-in), `G64_LOAD` for work needed by something visible or bound, `G64_STREAM` for
prefetch and higher mips.

### 3.4 Frame pipeline and synchronisation points

```
game thread           N: Begin..record..End           N+1: Begin..record..End
                            |                              |
frame buffers          [buf N] --queue--> render thread executes N        [buf N+1]
render thread                              exec N ......... present N      exec N+1
A1 (command stream, GPU)                        build lists, submit
```

- Three frame buffers (`FrameBuffer`, one arena each, 4.2). `recorded` counts frames closed by `EndFrame`, `completed` counts frames
  the render thread has finished executing (its last command is in A1's hands; **not** GPU completion, A1 owns its own fence pacing).
- `EndFrame` on the game thread: closes buffer N, publishes it (one release store + one event), starts buffer N+1. It waits only if
  `recorded - completed >= 2` after publishing (the game thread is two frames ahead); then it waits for `completed` to reach
  `recorded - 1`. Normally it does not wait. A frame lead of 2 is the maximum: three buffers, one recording, two in flight.
- `SwapBuffers` is a command (the render thread presents). The window's `Present` pacing (A1's latency waitable object, one frame
  queued) therefore blocks the render thread, not the game thread, which is the point of the design.
- Input latency is bounded: the game thread is at most 2 frames ahead of what the render thread has executed, and A1 holds one
  more frame at the GPU. The `render_thread_lead` option (default 2) can be set to 1 to trade throughput for latency.

Synchronisation points (everything else is lock-free; each point has a counter in the 10 s log line, as A1's submits do):

| # | Point | Why | Cost control |
|---|---|---|---|
| S1 | `EndFrame` lead 2 | pacing | the wait is the goal state when GPU-bound; logged as "game waited for render" |
| S2 | `Lock()/Unlock()`, slot 195 (flush-and-wait), `Flush(true)` from a non-frame context | stock semantics | drain to the current command; counted by caller |
| S3 | `ReadPixels`, `render.Capture`, `GetRenderTargetEx` readback | the caller wants bytes | drain, then A1's submit-and-wait; the only unavoidable frame hitch, measured per call; later an async variant for our own users |
| S4 | `Texture::Download`/lock of a texture the render thread may still read | data hazard | only when the texture was bound in an in-flight frame; otherwise no wait (epoch compare) |
| S5 | `Precache` of a material whose snapshot is needed now (`IsTranslucent`, `NeedsFullFrameBuffer...`) | value needed on the game thread | a service request to the render thread (3.6); expected sub-millisecond; counted |
| S6 | `Disconnect`, `ReleaseResources`, `HandleDeviceLost`, mode change | device state | drain, then the A1 call |
| S7 | `GetTextureHandle`-style queries that need a GPU object | none expected | an assert in debug builds; if the traces find one it joins this table |

### 3.5 Materials as data

`Material` (front, the 58-slot `IMaterial` in `gmod-material.md`; GMod-only slot 57 sets the "keep vars across `Uncache(false)`" byte at
`this+8`; `IMaterialInternal` 42 slots after it):
name (interned), texture group, shader pointer, `Var vars[]` (count from the shader's `GetNumParams()`, which already includes the base-class vars; the **order of params is the shader's**, because shaders index `params[]` by constant), flags, `VarBlock* published`,
`dirty` bit, state (`Parsed`, `ShaderInit`, `Ready`), reference count, `lastUseFrame`, proxies, `precached`.

`MaterialVar` is the 31-slot `IMaterialVar` (identical to V080, MS 6). 48 bytes: type, 16 bytes inline data (float x4 or int or the
interned string pointer), a pointer for matrices and textures, the owner and its index. `IsDefined`, `GetOwningMaterial`,
`GetName` and the internal getters read it directly; a setter marks the owning material `dirty`.

**VarBlock.** The render thread must never read a front `MaterialVar` (a proxy changes it while the render thread draws). `Bind` on the
recording side does:

1. if the material is `dirty` or has no published block, copy the vars into a new immutable `VarBlock` from the frame arena
   (48 bytes per var; a material with 40 vars costs 2 KB, only when changed), clear `dirty`, set `published`;
2. otherwise reuse the block of the previous bind (blocks live until the last frame that used them completes);
3. record `Bind(material, block, proxyData)`.

Shaders receive `IMaterialVar**` in `DrawElements`; the render side builds that array of pointers into the block (one per
block, cached on it). The block is a copy of `MaterialVar` objects with the same vtable, so a shader's `GetFloatValue` is
unchanged. Static materials (no proxy, no Lua change) are published once.

**Proxies.** `IMaterialProxy::Init(IMaterial*, KeyValues*)`, `OnBind(void*)`, `Release`, `GetMaterial`. They run on the game thread at
recording time of `Bind`, before the var block is built (this is the order of the stock queued path: observed in the SDK headers
that proxies take `void* pC_BaseEntity` from the game, inferred that the stock queued context calls them at record time; the conformance
trace confirms it, section 7.3). Proxy classes come from the proxy factory the engine hands us (`SetMaterialProxyFactory`,
slot 56) and from `client.dll` and GMod's own `.dll` factories; we create proxies exactly when the stock DLL does (material
`Precache`/`PrecacheVars`). `DetermineProxyReplacements` (internal 145) returns 0 as stock does.

### 3.6 The VMT: parser, KeyValues, shader binding

**Decision: our own parser for files, `KeyValues` only at the boundary.**

- `.vmt` text is a small subset of KeyValues: nested braces, quoted or bare tokens, `//` comments, `[$X360]`-style conditionals,
  `\` escapes in values, `#include`, and the `patch` shader with `include`, `insert`, `replace`, `include` chains. vstdlib's
  `KeyValuesSystem` interns every key through a symbol table behind one mutex and allocates per node, so parsing on workers
  would serialise on that mutex (inferred from the symbol-table design in `KeyValues.cpp` in `sdk2013/mp/src/tier1`; to be
  measured in phase 2 with 20,000 files from the VPKs: our target is under 10 us per average file on one core).
- Our parser reads from the file buffer into a `VmtDoc`: a flat array of `(key, value, parent, next)` entries over the file
  bytes plus a small string arena. Zero allocations per node. Keys are compared case-insensitively against the shader's param table
  (a perfect hash of its `GetParamName`s, built once per shader).
- `KeyValues` objects are built only where the interface needs them: `CreateMaterial(name, KeyValues*)` hands us one (we read it
  through the SDK's `KeyValues` class compiled into the DLL from `sdk2013/mp/src/tier1`, which GMod's layout equals, A1 observed the
  0x40-byte node layout and the symbol calls through `KeyValuesSystem()` slots 1 and 3), and `IMaterialProxy::Init` wants the
  `proxies` subtree as `KeyValues*` (built lazily, only for materials that have proxies, freed after `Init`). GetRecommendedConfigurationInfo (A1's
  reader of `dxsupport.cfg`) is unchanged.
- File access goes through `VFileSystem022` with path ID `GAME` (the stock one: observed in `gmod-filesystem.md`; the filesystem
  replacement B1 and its lookup cache serve us). One `ReadFile` call per `.vmt`, into a pooled buffer.

**Shader binding.** `Precache` of a material (the lazy step on first bind or explicit `Precache()`/`PrecacheVars`):

1. look up the shader by name in the table built from `ShaderDll::GetShader` of each loaded shader DLL (the fallback chain of
   `GetFallbackShader`, `wireframe` for `mat_wireframe`, the stock `SHADER_FALLBACK` rules of the dx level);
2. create vars from the parameter table, undefined, and apply the parsed values (stock `ParseMaterialVars` makes every parameter the
   file does not set an undefined var, RVA 0x10DCC; the `GetParamDefault` strings are help text for the tools and are never applied);
3. `InitShaderParams(params, name)`, then what stock `CShaderSystem::InitShaderParameters` does after it (RVA 0x49430): `$color` and
   `$alpha` default to 1, and every parameter still undefined gets its type's plain value (0, identity, white for a colour) except
   textures and strings, which stay undefined; then `IShaderInit`-driven `InitShaderInstance(params, shaderInit, name, textureGroup)` which
   calls our `LoadTexture`, `LoadBumpMap`, `LoadCubeMap`, `LoadTexture(…, frame)`: these look up the texture table and start
   streaming (6), never read a file;
4. shader-DLL load order: `stdshader_dx%d` by the DX level of A1's hardware config (95 reports as stock does), then
   `game_shader_generic_garrysmod`; both exactly as the stock strings say (MS 2).

**The shader entry lock.** `CBaseShader` keeps its working state in static members (`s_ppParams`, `s_pShaderShadow`, `s_pShaderAPI`,
`s_pMeshBuilder`, `public/shaderlib/BaseShader.h:273-285`; observed). Two threads inside one shader DLL at once is a data race. The
stock DLL avoids it with `ThreadAcquire`. We keep one rule: **every call into an `IShader` virtual
(`InitShaderParams`, `InitShaderInstance`, `DrawElements` in either pass, `ComputeModulationFlags`, `IsTranslucent`,
`NeedsFullFrameBufferTexture`...) is made with `ShaderEntryLock` held** (a plain `SRWLOCK`, hold time a single call, microseconds).
Dynamic passes run on the render thread. The snapshot pass (`DrawElements` with `pShaderShadow != null`) and the init calls run
wherever `Precache` runs: on the game thread when it is asked for a value, otherwise as a render-thread service request. The
lock is the whole synchronisation; there is no thread-affinity requirement on the shader DLLs. This requires one property of A1, to be
checked in `shaderapi12.cpp` (open question Q4): the `IShaderShadow` object records into a per-snapshot buffer and touches
nothing of the render thread's dynamic state.

**Snapshots.** `TakeSnapshot` result (`ShaderSnapshot`: per pass, A1's shadow-state handle, flags `SHADER_TRANSLUCENT`,
`NEEDS_FULL_FRAME_BUFFER`, vertex format, modulation flags) is cached per `(shader, var-values that the snapshot depends on)`. The key is the hash of the
vars the shader read in the shadow pass. We do not know which those are without instrumenting, so phase 4 starts with the stock rule
(one snapshot per material) and measures how many materials share a snapshot (inferred: hundreds of `LightmappedGeneric`
materials differ only in `$basetexture`); phase 5 adds sharing keyed by the hash of every var read through `IMaterialVar` during the
pass (the shadow pass runs under our lock, so we can count the reads; a material with a proxy-changed var that the shadow pass read
gets its own snapshot, which is also the stock behaviour).

### 3.7 Hardware config, `MaterialSystem_Config_t`, modes

`MaterialSystemHardwareConfig012` and `IMaterialSystem` slots 14-33 forward to A1 (`IHardwareConfigInternal`,
`IShaderDeviceMgr`, `IShaderDevice`), as MS section 4 lists them. Facts that do not change after device creation (`GetDXSupportLevel`,
`SupportsPixelShaders_2_b`, caps, 74 slots) are read once and cached on the game side, so a caller never crosses to the render
thread. Config is the 0x7C-byte struct, copied by value into the frame buffer when `OverrideConfig` changes it
(`ConfigChange` command), so the render thread's copy is consistent within a frame. `ForceHardwareSync`, `HandleDeviceLost`, alt-tab,
`AddModeChangeCallBack`, `AddReleaseFunc`/`AddRestoreFunc` keep stock order: release functions run on the game thread after the
render thread drained (S6), restore functions after A1 has the new device.

### 3.8 Colour correction, morphs, stub

- `COLORCORRECTION_VERSION_1`: 29 slots, the SDK `IColorCorrectionSystem`. Lookups are 32^3 volume textures blended by weights into an
  output; implemented as render-thread commands over A1 (a volume texture, one full-screen quad pass). Phase 7.
- `CMorphMgr` (17 slots) and `IMorph` (6): vertex-texture morph accumulators used by studiorender flexes. Defined by A3's needs; we serve the
  interface from phase 5 with the same recording discipline (morph data in the frame arena). Order in section 8.
- `VMaterialSystemStub001`: IMaterialSystem 129 + `SetRealMaterialSystem` (slot 129). Bodies forward to the real system (stub keeps it at +0x10;
  `CDummyMaterial`, `CDummyTexture`, `CDummyMesh` have dummy answers the client expects in tools mode). One file, mostly mechanical.

### 3.9 Extension interface `G64MaterialSystem001`

For our own DLLs only (A3, B2, the in-game module); the name is unknown to stock code, so stock never asks. Three methods to start:
`PrefetchMaterial(const char* name, G64Priority prio)` (read and parse the `.vmt` on a worker, resolve its texture names, start the low mips;
the material object is not created until `FindMaterial`), `PrefetchTexture(name, prio)`, and `GetStats(MsStats*)` (counters of
sections 3.4, 6). B2 calls `PrefetchMaterial` where datacache loads a model's material list; the loading bar work (docs/loading-pipeline.md) uses `GetStats`.

### 3.10 Console

The stock DLL registers ConVars and ConCommands (`mat_*`, `r_*` ones it owns). Missing one means `config.cfg` lines become
"Unknown command" and the video options page reads garbage. Phase 1 produces the census (every `ConVar` constructor static
initialiser in the stock binary: name, default, flags, help; REA string and `ConCommandBase` RTTI scan), the DLL registers
the identical list through the `ICvar` the engine hands us, `mat_queue_mode` included (default behaviour unchanged but a value
of 0 forces `render_thread_lead` to run the executor inline, which is also our debug mode). Commands that print internal state
(`mat_report_queue_status`, `mat_texture_list`, `mat_showmiplevels`, `mat_reloadallmaterials`, `mat_reloadtextures`, `mat_debug`...) are
implemented to the output format of the stock command where a script or tool might parse it; the rest print their own counters.

## 4. The queued context and command recording

### 4.1 One front context, one executor

Stock has two context classes (`CMatRenderContext` hardware path, `CMatQueuedRenderContext` the recording path), a common base
`CMatRenderContextBase` holding the shadow state, and 98 `CMemberFunctor` classes, one per recorded call shape (MS 8).
We have:

- `FrontContext`, the object `GetRenderContext()` returns on the game thread. It implements the 199 slots and keeps the **shadow
  state** the getters need (matrix stacks, viewport and render-target stacks, current material, clip planes, scissor, fog parameters,
  ambient cube, lights, current proxy, stencil state, flashlight state). Setters update the shadow and record; getters read the shadow. A setter whose
  value equals the shadow records nothing (redundant-state removal on the game side; A1 already removes it again on the back side).
- `BackContext`, the object `GetRenderContext()` returns on the render thread (thread-local cell as at +0x24C8 in stock, MS 3). It implements the same 199 slots **executing
  immediately** against A1; it is also the executor of the recorded commands. Shaders that call `GetRenderContext()` inside `DrawElements`
  get it.
- One command table. Each command has an id, a POD payload and an `Execute(BackContext&, const void*)` function. A recorded call is
  `Record<CmdBind>(args)`; the immediate (back) path calls the same `Execute` with the same payload. A command is written once, used by both paths, and
  mode 0 (`render_thread_lead` 0, debug) runs recorded commands inline: this is the single-thread test mode and the reason phase 4 can precede phase 5.

### 4.2 Frame buffer layout

A `FrameBuffer` is an arena of 1 MiB blocks (a pool, grown on demand, never shrunk below the high-water mark of the last 60 s;
the stock arena is 16 MiB fixed and dies with `CMatRenderCallQueue out of memory!`, we grow instead). Commands are written
back to back, 8-byte aligned: `{ u16 id; u16 size; payload }`. No vtable per command, no heap allocation, no destructors: payloads hold
ids, POD, and pointers to front objects that are alive by the epoch rule (3.2). Three kinds of data live beside commands in the same
buffer: **var blocks** (3.5), **vertex and index data** (4.5), and **inline blobs** (matrices that did not change as the sort of
absolute state, constants for `SetVertexShaderConstant`-style calls, small texture updates).

### 4.3 What the render thread does

```
loop: wait for buffer (or a service request) -> for each command: Execute -> end of buffer: A1 EndFrame/Present (if the buffer ends in SwapBuffers)
service mailbox: checked between commands, at most every 64 commands or 100 us: Precache requests, texture creations, uploads from the job
workers that need the back thread, readbacks
```

The thread holds nothing between buffers except back objects. It stays in the same A1 calling thread forever (A1's "calling thread records"
contract in `shaderapi-d3d12.md` holds with the render thread as that thread).

### 4.4 Mapping the IMatRenderContext slots (GMod numbering, MS section 5)

| Group (GMod slots) | Front behaviour | Recorded | Returns a value? |
|---|---|---|---|
| 0/1 BeginRender/EndRender | nesting count on the front context (`CMatRenderContextPtr` pairs are everywhere); GMod's stock slot 0 also calls MaterialSystem slot 120 "flush if the queue is too large" | none; slot 120 becomes "if the current buffer is above 12 MiB, publish it as a partial frame" (a mid-frame flush, A1 keeps going in the same allocator; replaces the stock warning and wait) | no |
| 2..37 matrices, viewport, clear color, depth range, scissor, `MatrixMode`, `Push/Pop/Load/Mult/Rotate/Translate/Scale/Ortho/PerspectiveX/PickMatrix` | shadow matrix stacks computed on the game thread (as stock's base class does) | the **absolute** result at the next bind/draw that needs it (lazy: `MatrixDirty` flags, one `SetMatrices` command per change of the top of stack, not one per `Translate`) | getters (`GetMatrix`, `GetViewport`, `GetFogMode`...) read the shadow |
| 4, 5, 6 render target | `SetRenderTarget(Ex)`, `GetRenderTarget`, `GetRenderTargetEx`: the RT stack on the shadow | `SetRenderTarget` | `GetRenderTarget` returns a front `ITexture*` from the shadow, no sync |
| 38 `CullMode`, depth, stencil (115-122), color mask, `OverrideDepthEnable`, `OverrideAlphaWriteEnable`(191), `OverrideColorWriteEnable`(192), 194-197 filter and blend overrides | shadow | state commands, de-duplicated | no |
| 52/53 `CreateStaticMesh/DestroyStaticMesh` | front mesh object with a CPU copy until uploaded (4.5) | `CreateStatic` (upload), `DestroyStatic` (deferred by epoch) | the `IMesh*` immediately |
| `GetDynamicMesh(Ex)`, `GetDynamicMesh` + `MeshBuilder` | front dynamic mesh, data written into the frame arena (4.5) | `DrawDynamic` | the `IMesh*` immediately |
| `Bind(IMaterial*, void* proxyData)`, `BindLocalCubemap`, `BindLightmapPage`, `BindLightmap` | proxies run here (3.5), the shadow current-material updated | `Bind(material, varBlock, lightmapPage, cubemap)` | no (`GetCurrentMaterial` 166 reads the shadow) |
| `DrawScreenSpaceQuad`, `DrawScreenSpaceRectangle` (14 args), `DrawClearBufferQuad` | | one command each, arguments inline | no |
| 112-114, 199-201 Set/Get{Float,Int,Vector}RenderingParameter | shadow array of 20 each (A1: 20 of each kind) | set | getters read the shadow |
| 141-144 BeginBatch, BindBatch, DrawBatch, EndBatch | batch mesh created on the front, vertex data in the arena | batch commands | `BeginBatch` returns the batch `IMesh*` |
| lights, ambient cube, flashlight state (0x98 bytes, GMod's layout), shadow depth bias, `FogMaxDensity` (165, 198) | shadow | state commands | getters from the shadow |
| `Flush(bool)`, `FlushHWState`, 195 flush-and-wait, 221 `ForceHardwareSync` | | `Flush` command; 195 and 221 are S2 | no |
| `ReadPixels` | | S3: drain, then execute on the back thread, wait | fills the caller's buffer |
| Occlusion queries (`BeginOcclusionQueryDrawing`, `End`, `OcclusionQuery_GetNumPixelsRendered(handle, flush)`) | handle table on the front | begin/end commands | `GetNumPixelsRendered` returns the last result the render thread published (atomic per handle), `-1` while pending (the value the stock hardware path returns for "not ready"); `flush` only submits (A1 contract) |
| 145/227 `GetCallQueue`, `GetCallQueueInternal` | stock hands out a queue the caller appends its own functors to (`IMatRenderContext::GetCallQueue`, `ICallQueue`: `QueueFunctor`, `CallQueueInternal`) | **we provide an `ICallQueue`** (our command type `CallFunctor`, payload: the functor object copied or owned by the caller per the `CFunctor` refcount contract). Used by client code that queues render-side work (datacache, client's `CMatRenderContextPtr::GetCallQueue`). The stock hardware context returns 0 here (MS 5) so callers handle null; we return the queue only while a frame buffer is open | the queue pointer |
| 183-189 Lock/UnlockRenderData, `IsRenderData`, Printf | arena-backed render data, debug print | commands | `LockRenderData` returns arena memory, no sync |
| 199-228 `IMatRenderContextInternal`: `SwapBuffers`, `BindStandardTexture`, `GetLightmapDimensions`, `On*` hooks (return true), `SetFrameTime`, 226 `MarkRenderDataUnused`, 228 queue-too-large | `SwapBuffers`: S1; 228 returns the 12 MiB test of the row above | | as listed |
| 229..235 class-only virtuals | not in the interface callers see; implemented as our own | | |

**Calls that must stay synchronous** are exactly: every call that returns a value computed from GPU state or from data not mirrored on the front side.
In this table: `ReadPixels` (S3), flush-and-wait (S2), render-target readback, a texture lock that reads (S4), and `Lock/Unlock`. Calls returning a front
object, a shadow value, a cached hardware fact, or an arena pointer never wait. Phase 1 tests this claim: the recorded traces list every slot
with a non-void return, and the replay asserts none of them waits unless it is on the list.

### 4.5 Meshes and vertex data

- **Dynamic**: `GetDynamicMesh*` returns a front `DynamicMesh`. `Lock` hands out a pointer into the current frame buffer's **vertex arena**
  (cached system memory: the game code reads and writes it in any order, which write-combined upload memory punishes), `Unlock` ends the
  range, `Draw` records `DrawDynamic(arenaOffset, vertexFormat, count, indexOffset, count, primitive)`. On the render thread the arena
  pages used by a frame are copied once into A1's upload ring (one memcpy per page, about 10 GB/s on the machines we test) and the draw
  uses the ring offset. `CMeshBuilder`/`CIndexBuilder`/`CVertexBuilder` run unchanged against the arena (they use only the lock result).
  The stock failure string `AllocVertices failed. Something is trying to render far too many things!` becomes growth of the arena plus a log line.
- **Static**: `CreateStaticMesh(format, group, material)` returns a `StaticMesh` with a CPU copy; at `Unlock` the data is recorded as a
  `UploadStatic` command (copied into the frame arena, then A1 `CreateStaticMesh` on the render thread). Until the first frame that contains
  the upload completes, a draw of that mesh is recorded after the upload in the same buffer, so order is by construction. The CPU copy is released when the upload
  executed (epoch).
- **Flex and morph**: A3's contract; the arena carries morph data.
- Modifying a static mesh (`ModifyBegin/Modify…/ModifyEnd`): like dynamic, applied through a command.

### 4.6 Game-thread budgets

Anything the game thread does in a frame that is not recording has a time budget, taken from `G64Core::ProfFrame` accounting:
`Precache`-style material init: at most 1 ms per frame when over a count of 4 (the first 4 per frame are free); texture promotions: 1 ms
(`texstream.h` Promote's `budgetTicks` is the existing model); lightmap float conversion goes to workers. Work over budget is carried to the
next frame. The conditions where work cannot be deferred (a `FindMaterial` whose result a caller reads at once) are the `Precache`
reads of 3.6; they do the parse and `InitShaderParams` at once and defer only `InitShaderInstance` texture binding, which is non-blocking anyway (6).

### 4.7 Errors, device loss, shutdown

Device loss and mode change drain the render thread, then A1's reset runs, then the restore functions (S6). `Shutdown`: stop publishing, drain, join the
render thread, release front objects, then A1. The render thread never calls into the engine except `ICvar` reads of values cached at frame start.
A command that cannot execute (A1 out of memory) is a fatal error as in stock and A1 ("the game ends with the message a mesh buffer gives").

## 5. Textures

### 5.1 VTF formats and the reader

The VTF header versions 7.0..7.5 (7.5 has resource entries; 7.3+ resource offsets), with `IVTFTexture` as GMod's (slots 0-53; no
`UnserializeEx` or `GetMipmapRange`, `gmod-vtf.md`) **not used** by us: external users (engine's own `CVTFTexture` instances in tools, shaderapi's
`TexImageFromVTF`) still see the stock interface, but our DLL reads files with its own `VtfReader`. Reasons: streaming needs ranged reads of single
mips (the stock interface unserialises the whole file), and the decode must run on a worker with no shared scratch (the stock path uses global
scratch buffers: `[20F5160..20F5178]`, `docs/loading-pipeline.md`).

Formats read (the `ImageFormat` enum of `bitmap/imageformat.h`, `IMAGE_FORMAT_*`): DXT1, DXT1_ONEBITALPHA, DXT3, DXT5, ATI1N, ATI2N, BGRA8888, RGBA8888,
ABGR8888, ARGB8888, BGR888, RGB888, BGRX8888, BGR565, RGB565, BGRA5551, BGRA4444, I8, IA88, A8, UV88, UVWQ8888, UVLX8888, RGBA16161616F, RGBA16161616,
R32F, RGB323232F, RGBA32323232F, P8, plus `NV_NULL`/null texture formats for render targets. P8 (palette) converts on the worker to BGRA8888 (no GPU support).
Which of these the corpus actually uses is measured in phase 3 (a full scan of the VPKs and the downloaded workshop VTFs we have: expected a handful of formats, with DXT1/5 and
BGRA8888 above 95%); the rest are implemented from the header's definition and tested by synthetic files. A1's rules apply (I8/IA88/BGR565/BGRA5551 stored as 8888;
V8U8, R32F, ATI2 read differently, `shaderapi-d3d12.md`): conversion is A1's, we pass the VTF's format and bytes, we do **not** convert twice.

Layout facts the reader uses: low-res thumbnail (DXT1, usually 16x16) first after the header, then mips **smallest to largest**, per mip per frame per face
per slice (frame outermost). That is why streaming is cheap: the file's tail is the large mips, its head is everything small.

### 5.2 Texture object and state

`Texture` (front, `ITexture` 30 slots, MS 6; ITextureInternal's 22 slots are ours to shape, nothing outside the DLL calls them except through the vtable of `ITexture`):
name, group, flags (the VTF flags: `NOMIP 0x100`, `NOLOD 0x200`, `PROCEDURAL 0x800`, `ENVMAP 0x4000`, `RENDERTARGET 0x8000`, `DEPTHRENDERTARGET 0x10000`, ...),
dimensions as the header says, `format`, `frames`, `faces`, depth, reflectivity, `residency { firstMip, mipsResident }`, `StreamState`
(`New`, `HeaderRead`, `StandIn`, `Partial`, `Full`, `Failed`), `ref`, `lastUseFrame`, `lastBoundFrame` (atomic, written by the recording `Bind` path), `handle` (A1 `ShaderAPITextureHandle_t`, valid when the render thread created the resource).

Questions that must be answered synchronously on the game thread (`GetMappingWidth/Height`, `GetActualWidth/Height`, `GetNumAnimationFrames`,
`IsTranslucent`, `GetImageFormat`, `GetLowResColorSample`, `IsError`): all come from the header. Creation of a `Texture` for a file name
therefore reads the **header** (first 64 KiB-aligned 4 KiB, which also holds the thumbnail) with a `G64_FRAME` job and the caller waits for it only if it
asks one of those questions before it completes. The header job usually finishes before the question is asked (`LoadTexture` is called in
`InitShaderInstance`, the questions come later). Cost when it does wait: one filesystem read of at most a few KiB, normally served by B1's lookup cache.

### 5.3 Mip caps: `mat_picmip`, texture groups, `-forceallmips` (the streaming pipeline itself is section 6)

`mat_picmip` (and the per-group picmips of `TEXTURE_GROUP_*`), `mat_forceaniso`, `ExcludedTextures` (slots 113/114: `SetExcludedTextures`,
`UpdateExcludedTextures`, the `vtf` "exclude" flag), `ITexture::ForceLODOverride`, `NOLOD`, `-forceallmips`: they set the **maximum resident mip** (the
largest mip we are allowed to load). Streaming raises residency up to that cap and never above; the picmip result is therefore identical to stock at steady state,
and a change of picmip is a residency retarget (no reload of the file header).

### 5.4 Render targets, procedural and regenerated textures

- **Render targets** (`CreateRenderTargetTexture`, `CreateNamedRenderTargetTextureEx(2)`, slots 84-87): allocation phase flags (`BeginRenderTargetAllocation` sets +FF4, `EndRenderTargetAllocation`
  calls A1's FlushBufferedPrimitives, MS 4) become: the `Texture` is created at once on the front; the A1 resource is created by a `CreateRenderTarget` command or, while no frame is open
  (loading, allocation phase), executed by the render thread's service mailbox with a completion counter that `EndRenderTargetAllocation` waits for (S2-style, only in allocation phase, which is
  load-time). RT sizes that depend on the back buffer (`RT_SIZE_FULL_FRAME_BUFFER`, `PICMIP`, `HDR`) are resolved on the front using the cached back buffer dimensions. Stock extras: `GetRenderTarget`/`PushRenderTargetAndViewport` and the `ForceDepthFuncEquals`... as the matrix of 4.4.
- **Procedural textures** (`CreateProceduralTexture`, `ITextureRegenerator`, `CreateNamedTextureFromBitsEx` slot 127's 0x28-byte `CTextureBitsRegenerator`, `CreateTextureFromBits` 126): the regenerator
  callback `RegenerateTextureBits(ITexture*, IVTFTexture*, Rect_t*)` is a **game-thread callback with an `IVTFTexture*` argument** (the interface of `gmod-vtf.md`, slots 0-53). Its contract needs a real `CVTFTexture`-shaped object. So `IVTFTexture` has a second implementation in this DLL
  (`ScratchVtf`: 54 slots with the reference semantics for `Init`, `ImageData`, `ConvertImageFormat`, `ComputeMipLevelDimensions`...; written against `vtf.h`, tested with `vtex_dll`-style inputs). The regenerated pixels
  are copied into the frame arena (`UploadTexture(handle, level, face, rect, format, bytes)`) and A1 uploads on the render thread. `Download` (slot 13) and `ReloadFilesInList` re-run the regenerator (as stock, on the game thread).
  GMod's HTML/DHTML panels, `surface.CreateFont` atlases and `render.Capture` results all go through here every frame in some servers, so this path has its own benchmark in phase 3 (a 1024x1024 BGRA8888 regeneration every frame: target under 0.3 ms game-thread).
- **Lightmap pages and dynamic lightmaps** (`CMatLightmaps` at +0x3F0, slots 88-96, 100-101, 112): page packing, sort ids, `UpdateLightmap(pageID, size, offset, floatImage, bump1..3)`, HDR pages in RGBA16161616F:
  the float-to-page conversion runs as jobs per page range (it is per-pixel float work, parallel and independent), results copied to the arena on the game thread's `EndUpdateLightmaps`.
  Page upload is recorded; no lock on the render side (A1 notes the reference locks only lightmap pages before anything is uploaded to them).
- **`SwapContents`, `SaveToFile`, `GetResourceData`, `SetTextureRegenerator`, `IsNormalMap`, `GetNormalDecodeMode`**: front-only, header-driven; `SaveToFile` needs readback (S3).

## 6. Streaming materials and textures

### 6.1 States and the stand-in

For a texture named by `LoadTexture` or `FindTexture` (the engine also loads map textures eagerly: 6,000 textures, 4 GB on one big RP map, `texstream.h`):

```
New --header job (G64_FRAME)--> HeaderRead --tail job (G64_LOAD)--> StandIn(low mips resident) --mip jobs (G64_STREAM / LOAD when bound)--> Partial --> Full
                                                                       \--> Failed (error texture, once, logged)
```

- **Before the header read ends**: the texture is bound to the **global stand-in of its type** (`standin2D` mid-grey 4x4, `standinCube`, `standinVolume`, `standinNormal` flat normal) created at start up. No draw ever waits.
- **After the header**: the VTF's own thumbnail (16x16 DXT1, `lowResImage`) is uploaded as the whole texture's lowest levels (the resource has its final format and
  mip count from now on). That is a near-correct average colour for the surface. `GetLowResColorSample` is answered from the thumbnail and `reflectivity`, with no GPU.
- **Tail job**: one ranged read of the file bytes from the smallest mip up to 32x32 (a few KiB; the tail of the file is the head of the mip chain) decodes and uploads levels
  64 and smaller. From here the surface looks right at distance.
- **Mip jobs**: mips above 64, one job per level, in order of size, each one ranged read (the file is mip-ordered smallest to largest, so each larger mip is the bytes before the previous one) plus decode on a worker plus upload.
  Residency up to the **cap** (5.3) and up to the current **budget** (6.4).

The first-use cost is therefore: header 1 read, tail 1 read, zero GPU work on the game thread. `texstream.h`'s measurements: capping at 512 starts high
mips low with a "one or two mip step" invisible in play, 128 was visible; our schedule follows that shape (tail then full chain by priority: mips above 512 come last, `G64_STREAM`).

### 6.2 What gets priority

A texture bound in the current frame (the `lastBoundFrame` store at record time, one relaxed store) is **wanted** and its next mip job is `G64_LOAD`;
unbound ones keep their `G64_STREAM` jobs. This is `texstream.h`'s Bind-marks-Wanted idea moved to record time and made native, so there is no hook on `Bind` and no
`CTexture` field hacking. Distance and screen coverage are not known to the material system (the engine has no feedback); the budget per frame (6.4) bounds how
fast the promotions of a bound texture go. A texture that was bound in the last 3 frames is never reduced (hysteresis).

### 6.3 Residency changes at the GPU

D3D12 textures have a fixed mip count and size at creation. Two choices: (a) full resource at the cap, SRV `MostDetailedMip` clamped to the resident level (no copy,
VRAM as stock); (b) a resource of exactly the resident levels, recreated with a copy on promotion (VRAM follows residency, transient copy). **Decision: (a) for phase 6,** because A1's heaps are
fixed-size, a promotion is one upload with no copy, and VRAM equals stock (so the only risk is not being better than stock on small cards). (b) is the measure
for later (open question Q8), once phase 6 data shows how often cards run out of memory. A1 needs one extension for (a): `SetResidentMips(handle, firstMip)` (SRV rebuild) and an upload
entry that is safe from workers (6.5). Both are in A1's `ShaderApiG64001` extension interface, an A1 task that gates phase 6.

### 6.4 Budgets and accounting

Per frame: at most `budgetMB` bytes of uploads recorded (default 16 MiB, adaptive: halved when the previous frame took over 20 ms of render-thread time, doubled up to 64 MiB when idle at loading). The first frames after a map
change get the loading budget (the loading screen is up). Residency totals are counted per texture group (`TEXTURE_GROUP_*`) and shown by `mat_texture_list` (the stock command's column layout).
A memory cap follows A1's budget query (VRAM of the adapter): above 80 % the least recently bound textures drop to the tail level (set `firstMip` higher, no I/O, the SRV clamp moves).

### 6.5 Threads and uploads

Decode runs on workers into a pooled buffer. The upload path has two forms:

1. through the render thread's service mailbox: `UploadMip(handle, level, bytes)` is queued and executed by the render thread with A1's normal `TexImage2D`/`TexSubImage2D`
   (always correct; costs render-thread time per mip, mitigated by combining a texture's mips in one request);
2. A1's thread-safe upload entry (`ShaderApiG64001::UploadMipAsync`): the worker writes directly into A1's upload ring and A1 records the copy. This is the performance path. The stock `IShaderAPI` has no such entry; we build it with A1.

Phase 3 uses form 1 so the material system is complete without waiting for A1; phase 6 adds form 2.

### 6.6 Materials

`.vmt` parse is synchronous for the reasons of 3.6 (the file is tiny; the stock cost is the dictionary, which `matcache.h` already shows to be the hot part, and VMT read plus parse
under the lookup cache is microseconds). What is asynchronous is **everything a material names**: textures (above), the `$envmap` cubemap, `$bumpmap`, the lightmap. `PrefetchMaterial` (3.9) lets B2
read and parse ahead; a prefetched material turns `FindMaterial` into a hash hit plus object creation. A materials whose `.vmt` cannot be read returns the error material immediately and logs once (never a retry per frame; `complain` is honoured).

### 6.7 What this means for the 50 ms rule

No frame-time path contains: a file read of a VTF, a decode, a GPU resource creation by the game thread, a shader compile (A1's warm-up), or a wait on the render thread outside S1-S7.
The remaining sources of long frames inside this DLL are: S3 (`render.Capture` by a server script), a very large `FindMaterial` burst (budgeted by 4.6 but not eliminated), and `Lock()` callers. Each has its counter in the slow-frame report (`ProfFrame`: our scopes `ms.record`, `ms.precache`, `ms.promote`, `ms.sync`).

## 7. Compatibility risks and how each is caught

The conformance approach is `gthruster64/native/conform/`: a recording proxy placed between caller and stock object (same shape, every slot filled, uncovered slots
through register-preserving thunks), a trace file, and a replay against a candidate with a difference report; its self test has fake objects with deliberate mutations
and checks each mutation is reported on its own slot. We reuse the writer, the thunks, and the replayer; the new part is the slot tables and the argument/return typing for six more interfaces.

### 7.1 What is recorded, in stock

Phase 1 builds `materialsystem` as a **recording shim** with the stock DLL beside it (`materialsystem_stock.dll`, copied from the game folder at install time by the launcher;
nothing of Valve's is redistributed): the shim's `CreateInterface` asks the stock one and wraps the returned objects. Wrapped: `VMaterialSystem080` (129+17), `IMatRenderContext` (199+30; the shim hands out its proxy as `GetRenderContext()`), `IMaterial`, `ITexture`, `IMaterialVar`, `IShaderSystem` (7),
`IShaderDLL`, `IMaterialSystemHardwareConfig` (74), `COLORCORRECTION_VERSION_1`. Recorded per call: slot, thread id, frame number, arguments (integers, floats, strings by value, pointers by object id,
`KeyValues` serialised, buffers by hash plus length), the return value, and the time. Traces are collected in game by the player (the shim is a launcher option) on at least five maps and three servers of different types, a session each, plus the offline scripted scenes of `sa12test`.

### 7.2 What is compared

| Layer | Compared | Tolerance |
|---|---|---|
| Interface return values | every non-void return of every recorded call, replayed in order against ours with a fake host that has the same files and cvars | exact, except pointers (compared as object ids) and timing |
| Material state | for each material found: name, shader name, every var by name and type and value, flags, `IsTranslucent`, `GetNumPasses`, `NeedsFullFrameBufferTexture`, `UsesEnvCubemap`, `GetMappingWidth` | exact |
| Texture state | dimensions, format, frame count, flags, reflectivity, error flag | exact |
| Downstream shader API calls | A1 is wrapped by a proxy in both runs; the sequence of calls into `IShaderAPI`/`IShaderShadow` per frame (state, bind, draw), normalised (handles to creation order, constants by value) | the per-frame **sets** of draws (shader, snapshot, textures, state) must be equal; order inside a frame may differ only where stock's order is not a rule (sorted opaque draws) |
| Pixels | the sa12test scripted frame and a set of recorded scenes, both materialsystems over the same A1 | per pixel with an error of 1/255 in 99.99 % of pixels; the rest listed by region |

### 7.3 Risks and detectors

| Risk | Detection |
|---|---|
| Wrong slot number or count in an interface (every GMod difference of MS section 4-6) | `ms12test` layout asserts (headers vs MS tables), a trap-stub build where every slot logs its index and returns, and the slot **coverage matrix** of the traces: any slot called in a trace but not implemented fails the replay |
| Struct layout mismatch (`MaterialSystem_Config_t` 0x7C, `FlashlightState_t` 0x98, `LightDesc_t` 88, `VertexFormat_t`, `ShaderStencilState_t`) | `static_assert(sizeof/offsetof)` against values recorded in `layout.txt` plus a run-time check of the first call that crosses the boundary |
| Hidden state coupling: engine code that reads CMaterialSystem fields by offset (`qms.h` and `matcache.h` read them, the existing patches do too) | the in-game module's patches that touch `materialsystem.dll` are **disabled** by name when our DLL is loaded (the `CheckSite` hashes fail, so they decline themselves); a grep of the traces for engine reads of the object is not possible, so a REA scan of engine.dll/client.dll for `[reg+0x398..]`-style accesses to the object returned by `VMaterialSystem080` is a phase 1 task (Q9) |
| Behaviour order: when a proxy runs, when `Precache` runs, when the error material is returned, texture group names, `Uncache`/`Reload` effects | the trace carries proxy `OnBind` and release calls; replay compares them in order; `mat_reloadallmaterials`/`mat_reloadtextures` are in the scripted scenes |
| Thread assumptions of callers (calls from non-game threads, `CMatRenderContextPtr` held across frames, `Lock` held while calling back) | thread id is in every record; the replay runs each thread's calls on a thread of its own with the recorded interleaving where there was one; `ms_stress` adds random delays (0-2 ms) to the render thread and the workers and checks results unchanged |
| Data races between front and back | debug build: every front object has an owner thread id, asserts on writes from another thread, and every `VarBlock`/arena page is page-protected read-only after publication in an "audit" mode |
| Draw differences (a missed state reset, wrong dynamic-state ordering) | the downstream call sets of 7.2 plus pixel compare; the first differing draw of a frame is reported with its material name |
| Lua-created materials (`CreateMaterial` with KeyValues, `Material("path.png")`, `GetRenderTarget`, `render.Capture`, DHTML textures) | scenes built from a script of the public Lua API calls are part of the corpus (Q12: the Lua calls are made by a test addon on a local server; the project rule about Lua is about our code, not about running scenes) |
| Shader DLL behaviour that depends on the stock DLL (the shaders may read `IShaderUtil`, `GetConfig()`, hardware flags) | trace of the calls the shader DLLs make into us (`IShaderSystem`, `IShaderUtil`, `IMaterialVar`, config), phase 4 starts with every one of them counted |
| Console variables or commands missing | the census (3.10) is the test: a diff of the names registered by stock and by us |
| Memory: 16 MiB arena removal, texture memory growth through stand-ins | counters in the 10 s log: arena high-water mark, residency totals; compared with stock process memory in the scripted load scene |
| Startup and `Connect` order (A1's factory, `SetShaderAPI` called twice message, filesystem and cvar factories) | an init-order test with a fake engine host that calls `Connect/Init/Shutdown` in the recorded order, including `Disconnect` + `Connect` again (mode change) |
| Unknown GMod-only slots: calling them with wrong semantics | section 9; until resolved they are implemented as the observed body, and each logs once the first time it is called |

Conformance runs offline, never in game: the GMod launch is not part of any test of this document.

## 8. Phases

Each phase ends in something testable offline. Sizes: new C++ lines in `native/ms/` (not counting tests) and the expected effort in engineer-weeks for one engineer who knows the code base.
Order relative to the other replacements: **A1** (shader API) done; **A2 phases 1-5 first, in this order**; **A3** studiorender and **B2** datacache start after A2 phase 4 and finish after phase 5 (they need the final mesh and render-context semantics of 4.4/4.5); **B1** filesystem is
independent but A2's prefetch (3.9) and header reads (5.2) are measured against its lookup cache, so B1 comes before A2 phase 6 if possible.

| # | Phase | Delivers | Offline test that ends it | Size |
|---|---|---|---|---|
| 1 | **Recording shim and census.** The wrapped interfaces (7.1), the layout headers (`native/ms/gmod`), the slot coverage matrix, the ConVar/ConCommand census, REA of the unknown slots that traces can't answer (section 9), the trace corpus from stock | `ms12test` layout asserts pass; the shim runs the stock DLL and writes traces; `conformselftest`-style self test of the new proxies with a fake system and mutations | the self test (each mutation reported on its own slot), the corpus replays against the shim itself with 0 differences | 3.5 kLOC, 3 weeks |
| 2 | **Names, VMT, materials without drawing.** `NameTable`, parser, patch/include, `Material`, `MaterialVar`, proxies, error material, `FindMaterialEx`, `CreateMaterial`, the missing list, `IMaterialSystem` slots 54-77, a null shader DLL host (loads the real stdshader DLLs and calls `GetShader`, `InitShaderParams`, `InitShaderInstance` with a fake `IShaderInit`) | `FindMaterial` over every `.vmt` in the VPKs gives the same vars as stock | the material-state comparison of 7.2 over 20,000 materials; parser benchmark (target under 10 us per file); lookup benchmark (under 100 ns) | 6 kLOC, 4 weeks |
| 3 | **VTF and textures (eager).** `VtfReader`, formats, `Texture` (30 slots), manager, `IShaderInit` texture loads, render targets, `ScratchVtf` and regenerators, bits textures, upload through the service-mailbox form; no streaming yet (a texture is full at once, on the calling thread) | all VTFs of the VPKs load and upload through A1; thumbnails and `GetLowResColorSample` match | texture-state comparison; pixel compare of each texture as read back from A1 against stock (sampled 2,000 textures including every format); regenerator benchmark | 7 kLOC, 5 weeks |
| 4 | **Shader binding and the immediate context.** `ShaderSystem`, `ShaderDll`, `ShaderEntryLock`, snapshots, `Bind`, `DrawMesh`, `BackContext` (all 236-class slots executing against A1 and the 30 internal ones), meshes (dynamic with the arena in "inline" mode, static), lightmaps, hardware config forwarding, config, modes, stub, cvars, `Connect/Init` order | **mode 0 material system**: single thread, no queue, complete interface | sa12test scripted frame through our materialsystem equals stock pixel for pixel; downstream call-set comparison on the recorded scenes; init-order test | 12 kLOC, 8 weeks |
| 5 | **Queued recording and the render thread.** Command table, `FrontContext` with shadow state, frame buffers, epoch freeing, the render thread and mailbox, S1-S7 with counters, `ICallQueue`, partial flush, occlusion results, snapshot sharing | mode 2 is the default; mode 0 stays as the debug mode | mode 0 and mode 2 give identical downstream call sets and pixels over all scenes; `ms_stress` (random delays, 1,000 frames); slow-frame report shows no wait outside S1-S7 | 6 kLOC, 5 weeks |
| 6 | **Streaming.** Header and tail jobs, mip jobs, stand-ins, budgets, residency cap and memory pressure, A1 extension (`SetResidentMips`, `UploadMipAsync`), `PrefetchMaterial`, group accounting, `mat_texture_list` | first use never reads or decodes in a frame | synthetic load scene: 6,000 textures of 4 GB streamed while a camera moves: no frame over 50 ms in the profile, residency reaches the cap, steady state equals picmip result of phase 3 | 4 kLOC, 4 weeks |
| 7 | **Rest of the surface.** Colour correction, morph manager (with A3), dynamic lightmap threading, debug interfaces, every remaining console command, `-forceallmips` and editor-material paths, device loss and alt-tab tests | feature parity list (generated from the slot coverage matrix) is complete | the coverage matrix has no unimplemented slot called in any trace; device-loss test with A1's fake; morph test with A3's scene | 5 kLOC, 4 weeks |
| 8 | **Bring-up, sharing and tuning.** Behind a switch `materialsystem_rewrite` (off by default until the checks below pass); snapshot sharing measured; budgets tuned; first in-game runs (the user runs the game, we log and fix) | | The in-game gate: 1% and 0.1% lows measured with the 30 s windows against stock on the same maps; no frame over 50 ms after load across five maps | 2 kLOC, 3 weeks plus in-game rounds |

Total about 45 kLOC and 36 engineer-weeks; phases 2 and 3 can run in parallel after phase 1 (they share only `Material`'s texture references through a small interface, `TextureRef`), which brings the calendar to about 28 weeks with two engineers.
The in-game gate for the 2x goal is not met by A2 alone: the CPU part of it is (the render thread and the removal of stock stalls) but most of the final number depends on A3 and B2, so A2's own exit test is the
frame-time measurement of the material-system scopes, not average FPS.

## 9. Open questions

| # | Question | Resolution |
|---|---|---|
| Q1 | The GMod-only `IMaterialSystem` slots 120 (flush-if-large; its caller is the queued context slot 0), 121 (forwards to `CTextureManager` slot 35), 122/124 (missing-material list lookup/insert; engine sites 0xF7746, 0xF78D4, 0x755E1, 0x7943C), 123 (`GetRealTimeVersion` of the error material), 125 (clear list + cvar), 128 (`void(bool)`, byte at +0x2003030) | Phase 1: read the traces for the arguments and callers; REA of `CTextureManager` slot 35 (0xDB758 vtable slot, 0xB8C08+0x118) and the code after the byte at +0x2003030 (who reads it: `xrefs` on the field offset in materialsystem, then its readers); engine call sites decompiled at the four RVAs with the receiver proven from the global's load |
| Q2 | Is slot 128 `OverrideRenderTargetAllocation` (signature fits, byte differs from +FF4)? Do `SetRenderTargetFrameBufferSizeOverrides`, `GetDisplayDeviceName`, `NewTextureCompositor`, `AsyncFindTexture` exist some other way? | Phase 1 trace plus REA: find the readers of +0x2003030; scan engine/client for the unknown slot calls; if no caller exists in any module the slot is a documented no-op with a log-once |
| Q3 | IMatRenderContext 194-198 identities, 195 flush-and-wait, `AsyncCreateTextureFromRenderTarget` | Phase 1: trace arguments (a bool+int pair is the filter override, a float return is `FogMaxDensity`); call-site scan of client.dll for each slot index; the stock bodies are already mapped (MS 5) so the semantics are known, only the names are open and we only need behaviour |
| Q4 | Is A1's `IShaderShadow` usable from the game thread while the render thread draws (per-snapshot recording, no shared dynamic state)? The design (3.6) depends on it | Read `shaderapi12.cpp` shadow code; add a thread-ownership assertion test in `sa12test` that builds a snapshot on thread B during a draw on thread A. If it fails, snapshots go to the render thread and S5 becomes the normal path (service request), which is slower at first use only |
| Q5 | Does the stock queued context run proxies at record time? Which thread runs `Precache` in queued mode (observed `ThreadAcquire` around it: MS 8, sampling the strings `CMaterialSystem::ThreadAcquire`) | Phase 1 trace thread ids and order; REA of `CMatRenderContextBase::Bind` and `CMaterial::PrecacheVars` callers |
| Q6 | The queue call shape of `ICallQueue` as GMod's client uses it (`GetCallQueue` returns 0 in the hardware context; who calls it) | Trace `GetCallQueue` callers; RTTI of the 98 `CMemberFunctor` classes gives the argument shapes (MS 8) for any we must also accept |
| Q7 | Unknown class-level slots of `CMatRenderContext` 229-235, `CMaterialSystem` 146, `CMaterialVar` 31/33, `CDummyTexture` 30 | Not in any interface callers can reach; if the trace shows an indirect call through those slots we REA that site, otherwise they are our own private methods |
| Q8 | Streaming memory model: (a) full resource and SRV clamp, or (b) exact-size resources with copy | Phase 6 measurement on a 6 GB card and the RP map of `texstream.h`; (b) only if (a) fails the memory goal |
| Q9 | Engine and client code that reads `CMaterialSystem` fields by offset or calls through a cached sub-vtable of the object (the existing patches do; engine might too) | REA: search engine.dll/client.dll/studiorender.dll for loads from the object pointer at the offsets of `qms.h`/`matcache.h` and for `[reg+0x10]` (the `IShaderUtil` subobject) |
| Q10 | Which cvars the stock DLL owns and which it only reads | Phase 1 census (3.10) by RTTI `ConVar` statics and the string table; `ICvar::FindVar` of each name against the stock run |
| Q11 | Which VTF versions and formats the corpus holds (5.1) | Phase 3 corpus scan (VPKs, workshop VTFs we hold) before the format list is frozen |
| Q12 | Lua-driven scenes for the corpus (7.3) | A test addon on a local server, run by the user; a scene is only a list of API calls and does not change game behaviour |
| Q13 | `InputSystemVersion001`, `NetworkSystemVersion001`, `VProcessUtils001`, `VMDLLIB001` requests: reached in a normal session? | Trace of the stock DLL's calls to its factory; if none occurs they are not requested |
| Q14 | The `cvar` data export versus the cell the create function reads (MS 11.11) | Both set from the same `ICvar*` at `Connect`; the engine writes the export; the traces record which one the engine sets |
| Q15 | Size of the VMT parse gain over vstdlib `KeyValues` | Phase 2 benchmark, same 20,000 files, both parsers; if the gain is below 3x the parser stays, since thread safety on workers is the main reason, not speed |

## 10. Risks that could change the plan

1. **Shader DLL thread safety (3.6).** The entry lock covers `CBaseShader` statics. Shader code that keeps other state across calls (static caches in GMod's own
   `game_shader_generic_garrysmod.dll`, which we have not read) could still race with the render thread. Phase 4 includes a read of every static in that DLL (REA) and a stress run with the snapshot pass on the game thread and dynamic passes on the render thread.
2. **Front/back split coverage (4.1).** The `FrontContext` shadow state has to answer every getter the engine and client use; one missed getter means a stale
   answer (a wrong viewport, a wrong current material). The coverage matrix of phase 1 lists them; the replay compares every returned value.
3. **GMod-only slots (Q1-Q3).** Seven material-system slots and five context slots have bodies read but not semantics proven; a wrong guess changes engine behaviour (missing materials,
   render-target allocation).
4. **Regenerator callbacks (5.4).** `ScratchVtf` must behave like `CVTFTexture` for every call the callbacks make, including undocumented orders; the callers include client and
   GMod's own code that we cannot read in full.
5. **Memory under streaming (6.3).** Model (a) uses stock VRAM, so cards that fit stock still fit; the risk is the stand-in textures and the thumbnails adding system memory
   to a process that is already near the address space limit in some servers (x64, so low).
6. **Scale of the work.** 45 kLOC for a binary of 1.1 MB: the stock DLL contains code (editor materials, the stub, Hammer paths) that a player never runs; section 3.1's list omits it on purpose. If
   the traces show a caller of an omitted path, that path is added to phase 7.

## 11. Phase 2 status: names, VMT, materials without drawing

Code: `gthruster64/native/matsys/` (`names`, `vmt_parse`, `vmt_patch`, `material_var`, `material`, `material_dict`, `diag`, `shader_catalog.h`, `gmod/imaterial*.h`). Build and test: `native/build-matsys.cmd` (runs `obj\matsystest.exe`, 147 checks).

### 11.1 Results

| Exit test | Result |
|---|---|
| NameTable lookup (50k names) | 40-70 ns per hit (target under 100 ns); normalise plus lookup about 95 ns; cached FindMaterial by raw name about 60 ns |
| Parser over every .vmt in the game's VPKs plus 2 loose files (6,528 files) | 2.0 us per file (target under 10 us); one file fails to parse (`tank_glass001_dx60.vmt`: EOF instead of keyname, a truncated stock file) |
| Full material load (patch expansion, shader, vars) over the same files | 6,525 loaded, 54,300 vars, 16 us per material including file reads from memory; 3 resolve to the error material (`models/boxrocket_chell_head/face_1.0`, `_0.5`, `_0.0`: the stripped extension makes the name not exist, as in stock) |
| Material-state comparison against stock over 20,000 materials | NOT done: it needs the stock DLL running inside the game (open problem 1) |
| Q15 comparison against vstdlib KeyValues | NOT done: no x64 tier1/vstdlib; an oracle from `KeyValues.cpp` was not attempted |

The corpus has no patch files (0 of 6,528), so patch expansion is verified by unit cases only (insert, replace, nested sections, two levels, the 10-include limit, invalid and failing includes), not against real files.

### 11.2 Facts from the stock materialsystem.dll (sha256 2f26f006...e788)

Each fact below is marked V when the REA call that produced it was preceded by `open_binary` on materialsystem.dll in the same batch and its output named functions and strings of that DLL (the coordinator's shared-session warning), or U when it was gathered in the earlier part of the work, before that discipline, and not re-run.

- V. `ParseMaterialVars` (0x10940): creates the four int vars `$flags`, `$flags_defined`, `$flags2`, `$flags_defined2` first; more than 256 vars is a fatal Error; a key matching a flag name sets or clears its bit in `$flags` and the same bit in `$flags_defined`, with "Flag is multiply defined" on a repeat; a repeated var gives "Variable is multiply defined"; sections never become vars.
- V. `CreateMaterialVarFromKeyValue` (0xD700): the name is the part after the last `?`; int and float keys make number vars; a string tries the 16-number matrix form, then `center/scale/rotate/translate`, then a `[ ]` or `{ }` vector (`{ }` divides by 255), then a plain string; an empty string makes no var; a vector element that does not parse warns and makes no var.
- V. Key conditionals (0x11E50, text before `?`, `!` negates): `lowfill`, `GPU>=1/2/3`, `GPU<1/2/3` are decided by machine state; `gameconsole`, `SonyPS3`, `srgb_gameconsole`, `LowQualityCSM`, `HighQualityCSM` reject the key; four more tokens (strings at 0xAE5E8, 0xAE5EC, 0xAE5F4, 0xAE5F8) test runtime state and were not decoded; our code rejects them as unknown.
- V. Shader selection (0x1F570): no shader gives "Wireframe"; the alias table (`zp_*`, `sdk_*`, `grass`, `character`, `splinerope`, `black`, `SurfaceGGX`, `WorldGGX`, `VertexBeckman`) is `ResolveShaderAlias`; an unknown shader warns and uses Wireframe, an unknown "patch" uses LightmappedGeneric; `$fallbackmaterial` reloads the file named there (not implemented).
- V. Flag names exist as strings in the DLL (`$no_fullbright`, `$softwareskin`, `$nodecal`, ...); the order in `material.cpp` is the SDK bit order with the DLL's spellings; the full pointer table at 0xDB660 was not decoded, so the order is U.
- U. CMaterialVar vtable (RVA 0xB3420, 34 entries) and setter semantics, the autodetect algorithm (0x27DF0), `GetStringValue` formats, the patch expansion algorithm (0xCD60, 0x10380, 0xFCC0), the include path rule (0x6AD40), and that the loader does not enable escape sequences. These came from the first REA pass, which ran while other agents were switching the shared session; patch and escape items were re-run with the correct binary at the time, the setter items were not re-run. `SetVecComponentValue` (0x281B0) is implemented from memory of the SDK, not from the disassembly.

### 11.3 Decisions

- Own abstract interfaces in `matsys/gmod/` with GMod's slot order; `Material` has 100 virtual slots and no destructor slot, `MaterialVar` 31. The test calls slots by number (`MaterialVar` 1-30, `Material` 0-90, 94-95), which pins the order for every slot called.
- `IMaterialVar`'s inline fields (+0x08 string, +0x10 int, +0x14 vec4, +0x24 type bits, +0x26 symbol) are kept in step by every setter; they are asserted with `static_assert`. The derived-part layout (+0x28 on) is not copied: nothing outside the DLL reads it.
- `Material` keeps the final patch-expanded document and rebuilds its vars from it on `Precache`/`Uncache`; `PrecacheVars(KeyValues*...)` ignores its arguments (we have no KeyValues).
- The shader side is a `ShaderCatalog` (name plus parameter names and defaults). The test uses a data table. Loading the real stdshader DLLs to fill it is not done (open problem 2).
- `CreateMaterial` always makes a new material, as stock does (0x19B70 constructs one, `AddMaterialToMaterialList` 0x12FE0 inserts into a tree that keeps duplicates); a name already taken stays with the first material and passes to the second when the first is freed.

### 11.4 Open problems

1. The state comparison against stock needs a recording of stock material state (names, shader, var types and values) from the running game, replayed through `MaterialDict`. Not written.
2. The null shader host (`GetShader`, `InitShaderParams`, `InitShaderInstance` from the real stdshader DLLs) is not written; default values for shader parameters are therefore test data.
3. Texture, proxy, state-snapshot slots return "not loaded" values until phases 3-6; `GetMappingWidth/Height` return 0.
4. The error material's definition (`Wireframe`, `$color [1 0 1]`) is a stand-in; the stock one was not read.
5. `$fallbackmaterial`, the undecoded conditional tokens, `SetVecComponentValue`, and `CreateMaterial` on a duplicate name need REA against the stock code.
6. The `NameTable` is single-thread; worker-thread readers (3.2) need a seqlock or a snapshot.


## 12. Phase 4 status (first part): shader binding and the immediate draw path

Code: `gthruster64/native/matsys/` (`gmod/ishader.h`, `shader_dll`, `shader_system`, `render_state.h`, `shader_services.h`, `immediate_context`, `drawtest.cpp`). Build and test: `native/build-draw.cmd` (builds sa12 and our files with the SDK headers, runs `obj\drawtest.exe`).

### 12.1 What exists

- `ShaderDll` loads `stdshader_dx9.dll` (its own folder searched for tier0 and vstdlib), asks `CreateInterface("ShaderDLL004")`, connects it with a factory serving `ShaderSystem002`, `MaterialSystemHardwareConfig012`, `VMaterialSystemConfig002` and forwarding the rest (the test forwards `VEngineCvar004` to the game's own vstdlib). `LoadedShaderCatalog` is the `ShaderCatalog` of the loaded shaders (phase 2's open problem 2); a shader's parameter list is read when the shader is first asked for, because walking the table of some stock shaders (screenspace_general family) faults.
- `ShaderSystem` serves `IShaderSystem` (7 slots; slot 1 is the two-sampler `BindTexture`, MSVC's reverse overload order, from the bodies at 0x480E0 and 0x48110) and `IShaderInit`. Every call into an `IShader` virtual is made under one SRW lock. The shadow pass (`DrawElements` with the shadow object) runs per modulation group; `TakeSnapshot` stores up to 4 snapshots per group (stock: 0x4B3B0); the dynamic pass calls `BeginPass`, and the shader's `DrawSnapshot` runs `RenderPass(pass, count)`, `InvalidateDelayedShaderConstants`, `BeginPass(next)` (stock: 0x48B00). Groups are indexed by `ComputeModulationFlags` (0..31) and made on first use, group 0 at precache.
- `Material` holds its `IShader*` and `ShaderRenderState`, reports vertex format and translucency from the snapshots, and `DrawMesh` (slot 72) calls the shader system. `Precache` runs `InitShaderParams`, the fallback chain, `InitShaderInstance`, group 0. A real shader's parameter list is followed position by position (it indexes `params[]` by its own numbers).
- `ImmediateContext`: render target, matrices of a pixel space (y up), clear, `bind`, dynamic and static meshes, `drawQuad`, `readPixels`, all through sa12's `IShaderAPI`/`IShaderDevice`.
- Interfaces for the parallel work: `TextureServices` (load by name, cube maps, `ITexture*` to shader API handle) for phase 3; the shader entry points above for `g64shaders` (a DLL that exports `ShaderDLL004` loads through `ShaderSystem::loadShaderDll` as is).

### 12.2 Test result (RTX 3060, validation layer on)

36 real materials of 7 shaders (LightmappedGeneric, LightmappedReflective, UnlitGeneric, UnlitTwoTexture, VertexLitGeneric, WorldVertexTransition, Sprite) bound and drawn into a 512x512 target: 27 quads, 27 passes expected, 27 draws in sa12, 0 skipped, no validation errors, `Material::IsTranslucent` equals sa12's `IsTranslucent` over every snapshot, textures reach sa12 through `IShaderSystem::BindTexture`. The snapshots carry the states the shaders ask for (blend, depth write, sampler masks, shader names: logged by sa12).

### 12.3 Round 2: textures, lightmaps, render context

- `StreamingTextureServices` serves `TextureServices` on the texture library. Textures reach sa12 by import: `Sa12ImportTexture` takes the library's `ID3D12Resource`, sa12 never issues barriers for it, the caller writes the linear and sRGB descriptors, and a mip stream-in retargets the handle (`Sa12RetargetTexture`). Samplers come from the VTF flags.
- `LightmapPages` allocates RGBA8888 pages through sa12; `ShaderUtil` serves `IShaderUtil` for sa12 (lightmap ids bind the current or the white page).
- The black quads of round 1: pixel shaders multiply by the tone-mapping scale (c30), which sa12's `ResetRenderState` zeroes. `ImmediateContext::bind` now sends it with every bind (`RenderContext::SetToneMappingScaleLinear` sets it).
- `RenderContext` serves GMod's 199-slot `IMatRenderContext` in the immediate form; calls that need later phases (render target stack, morphs, colour correction, batches, screen-space quads) are reported once and do nothing. `Bind` runs the material's proxies first. Proxies from the .vmt "Proxies" block are not created yet: that needs the game's KeyValues.
- The shader's per-material cache is deleted through its virtual destructor when a material is uncached or destroyed.
- Pixel check, honestly: stock `materialsystem.dll` was not run offline and the g64shaders path was not used. The reference is the textures' own average colour (opaque UnlitGeneric, 5 of 5 within 40/255) plus relative lightmap checks (gradient page darker than white, 12 of 12; brighter on the right, 11 of 12). VertexLitGeneric stays black because the test sets no lights.

### 12.4 Open

1. `IsVertexLit` is approximated by `$model`; the stock rule was not found (the REA string search has no hit for the method name and the `$model` string is only used in the error-material setup at 0x1800194f0).
2. `MaterialSystem_Config_t`: only the size (SDK 128, GMod 124) is checked, not field by field.
3. Sampler defaults are from memory, not REA. Lightmap page sizes, the packer and the bump layout were read from the binary (section 14.4).
4. Render-target textures and `DrawClearBufferQuad` are done in phase 5 (section 14.3); the clear quad's geometry is a guess.
5. The engine-facing lightmap slots are done as a plain class (section 14.4); the front `IMaterialSystem` object that forwards to it does not exist yet.
6. Shaders of materials/dev (full-screen effects) fault inside the stock DLL with stand-in textures; not drawn.

## 13. Phase 7 status: the rest of the surface

Sources are in `gthruster64/native/matsys/`; `build-matsys-p7.cmd` builds and runs `p7test.exe` (172 checks, all
passing; every slot a foreign DLL calls is called through the raw vtable). Stock facts below are from the stock
materialsystem.dll (sha256 2f26f006...e788), read offline from the file with a disassembler because the shared
REA session kept switching to other targets.

### 13.1 What exists

| Part | Files | Binary that forces the layout |
|---|---|---|
| ICvar (34 slots), ConCommandBase / ConCommand / ConVar with the x64 layout (vptr 0, next 8, registered 0x10, name 0x18, help 0x20, flags 0x28; ConVar: IConVar vptr 0x30, parent 0x38, default 0x40, string 0x48, length 0x50, float 0x54, int 0x58, min 0x5C/0x60, max 0x64/0x68, change callback 0x70, GMod override string 0x78, size 0x80) | `gamesdk/console_interface.h`, `gamesdk/convar.h/.cpp` | engine.dll (it registers, reads and sets them) |
| The 77 console objects and their change callbacks, the 66-name dxsupport whitelist and its apply function | `console.h/.cpp`, `console_census.inc` (generated from `docs/gmod-materialsystem-cvars.md`) | engine.dll and every cfg/launch-option user |
| `COLORCORRECTION_VERSION_1`, 29 slots, 64-bit handles | `color_correction.h/.cpp` | client.dll (colorcorrectionmgr) |
| `CMorphMgr` (17 slots) and `IMorph` (6 slots), data side | `morph.h/.cpp` | studiorender (ours) and the shader API |
| Proxy factory hookup and per-material proxy sets | `material_proxies.h/.cpp`, `Material`, `MaterialDict::proxyHost` | client.dll (IMaterialProxy, IMaterialProxyFactory) |
| `MaterialSystem_Config_t` (0x7C bytes, defaults equal to the stock bytes at RVA 0xDB080) | `gmod/material_config.h` | engine.dll and the game DLLs (read by offset) |
| Slots 55/56 and the GMod-only 120-125, 128 | `system_tail.h/.cpp` | client.dll / server.dll |

Not done here: the `VMaterialSystemStub001` stub (not in the P7 brief), `UpdateConfig` / `OverrideConfig` cvar logic
(slots 15 and 16: not decoded), the KeyValues bridge implementation (KeyValues is a tier1 type; the integration
supplies `ProxyKeyValuesBridge`), the drawing side of the morph accumulation pass and of the colour-correction blend
pass (both belong to the render backend and are reached through `MorphHost` / `ColorCorrectionHost`).

### 13.2 The GMod-only IMaterialSystem slots

| Slot | Stock address | Meaning | Evidence |
|---|---|---|---|
| 120 | 0x1C820 | `FlushIfRenderQueueTooLarge()`: when the render context's call queue is over its limit it prints "Render queue too large, flushing! ...", waits for the async job and flushes the context | the string and the context-slot calls in the body |
| 121 | 0x1CA20 | `TextureExistsByName(const char*)`: the texture dictionary lookup of the texture manager (its slot 35) | forwards to 0x4E570 which compares the dictionary index with 0xFFFF |
| 122 | 0x1C980 | `IsMissing(const char*)`: lookup in the missing-material tree | body walks the tree at +0x3C0 |
| 123 | 0x1C910 | `GetErrorMaterialRealTimeVersion()`: the error material's slot 94, or null | loads the error material global and calls vtable +0x2F0 |
| 124 | 0x1C9C0 | `NoteMissing(const char*)`: insert into the missing tree when absent | the insert half of the lookup in 122 |
| 125 | 0x1C3B0 | `ClearMissing(bool unloadUnreferenced)`, stock symbol name `GMOD_ClearMissing`: clears the list; with the flag also uncaches unused materials, and with `gmod_unload_test` set removes unreferenced ones first; prints "GMOD_ClearMissing during multicore!" when threaded | the string, the cvar read, the call to slot 66 |
| 128 | 0x1CA10 | `SetFlag(bool)`: stores a byte at +0x2003030, initial value 1 (constructor at 0x1628B) | written at 0x1CA10 and read when a lightmap allocation begins: it is the page size scale (section 14.4). Earlier note that nothing reads it was wrong |

`mat_proxy` going from non-zero to zero uses slot 125 with `false`, then slots 65 and 67 and the shader-object
release and restore of the shader utility; `ConsoleHost::proxyModeDisabled` carries that.

### 13.3 Decisions and open points

- MSVC lays the overloads of an interface out in reverse declaration order within the first class that declares
  them; every interface here is declared as the SDK does and the slot numbers are asserted in `p7test` by raw
  vtable calls (colour correction `GetLookupWeight(int)` is slot 5, the handle form 6; `IConVar::SetValue` int,
  float, string are secondary slots 0, 1, 2).
- The ConVar here does not register itself through a static list; `MaterialConsole::registerAll` registers every
  object it owns through the engine's ICvar and `unregisterAll` removes them by DLL identifier.
- Names of CMorphMgr slots 10, 11 and 13 and of IMorph slot 4 are by behaviour only; CMorphMgr slot 0
  forwards to slot 65 of an object in the global at 0x2108AB0 whose purpose is not resolved.
- `Material::HasProxy` and `CallBindProxy` are real now; proxies are built once on the game thread (at creation,
  at a bind or a refresh, never in `Precache`, which the render thread runs while it draws) and released on `Uncache`. The proxy teardown through `DeleteProxy` was not seen in the stock binary and is assumed.

## 14. Phase 5 status: the queued render context

### 14.1 What exists

| piece | files | role |
|---|---|---|
| frame buffers | `frame_buffer.*` | per-frame command arena (16-byte headers `{run, payloadBytes}` and payloads), stable data pages for vertex and index data, a list of retained objects each with its release function |
| render queue | `render_queue.*` | published buffers in order, the render thread `MatRender`, a lead of at most 2 frames, `runSync` (publishes first, runs a service on the render thread, waits), `drain`, `shutdown`; `threaded=false` runs the same buffers inline at publication |
| queued context | `queued_context.*`, `queued_mesh.*` | GMod's 199 `IMatRenderContext` slots on the game thread; calls are recorded as `{member pointer of RenderContext, packed arguments}` and replayed on the render thread through the immediate `RenderContext` |
| variable snapshots | `var_block.*`, `Material::drawParams` | a bind records an immutable copy of the material's variables; shaders on the render thread read the copy |
| render targets | `render_target_stack.h`, sa12 RTV/DSV import | one stack class on both sides, `_rt_*` textures import with RTV or DSV views |
| clear quad | `clear_buffer_quad.*` | `DrawClearBufferQuad`: 8 manual materials of the stock shader `BufferClearObeyStencil` |
| lightmaps | `image_packer.h`, `lightmap_layout.*`, `lightmap_system.*` | `AllocateLightmap` and friends |

Binary compatibility that forces a layout: the 199-slot vtable (client.dll, engine.dll, vguimatsurface.dll call it), `IMesh`, `IVertexBuffer`, `IIndexBuffer` (called by every user of a mesh), and the shader DLLs' `IMaterialVar` array (stdshader_dx9.dll reads the variables through it). Everything between the front and the render thread (the command encoding, the queue, the blocks) is ours.

### 14.2 Rules

- The game thread is at most `maxLead` (2) frames ahead: after publishing frame N it waits only while published, unexecuted frames number more than 2. It never waits otherwise at `endFrame`.
- A recorded frame keeps what it uses alive: materials (one reference per buffer, `Material::lastQueuedFrame` holds the buffer serial), variable blocks (intrusive count, one reference per buffer plus the material's own), textures (one per buffer through `TextureServices::retain`), static meshes (deleted after the frame that destroys them ran). References are given back on the game thread when it collects finished buffers (`collectCompleted`), so no count is atomic.
- Proxies run at record time on the game thread. The render thread never touches Lua, proxies or game state.
- The game thread keeps the matrix stacks (the same `sa12::Transforms` class), the render target and viewport stack, fog, flashlight mode, tone mapping scale, bone count and local cubemap, so getters answer at once and equal what the shader API holds once the frame ran (tested).
- Calls that return what only the render side knows run on the render thread after everything recorded before them (`runSync`): `ReadPixels`, `ReadPixelsAndStretch`, occlusion query create and result, static and dynamic buffer creation and destruction, selection mode, precaching a material that is not yet ready.
- A dynamic mesh keeps its vertices on the game side until `Draw`, copies them into the frame's data page and records one `DynamicDraw`; the render thread writes them into sa12's dynamic mesh (adding that mesh's first vertex to the indices) and draws. Static meshes have a twin made on the render thread; locks record an upload of the written range; `SetColorMesh`, `SetFlexMesh`, `SetPrimitiveType`, `Draw` and `Destroy` are recorded.
- `Material::changeId_` is atomic (shaders write variables from the render thread); `ShaderSystem::drawMesh` and `Material::DrawMesh` read `drawParams()`.

### 14.3 Render targets and the clear quad

`SetRenderTarget(Ex)`, the four `PushRenderTargetAndViewport` overloads, `Pop...`, `GetRenderTarget`, `GetViewport`, `CopyRenderTargetToTexture(Ex)` and `CopyTextureToRenderTargetEx` work for `_rt_*` textures. Depth is the explicit depth texture of a push, else the colour target's own depth (`apiDepthHandle`), else `SHADER_RENDERTARGET_DEPTHBUFFER` (sa12 makes a size-matched shared one). Inferred, not seen in the binary: setting colour target 0 resets the viewport to the target's size.

`DrawClearBufferQuad` draws a clip-space quad (z = 1, one BGRA vertex colour) with `BufferClearObeyStencil` (`$CLEARCOLOR`, `$CLEARALPHA`, `$CLEARDEPTH`, one material per 3-bit combination). The stock quad geometry was not read; the shader and its parameters were.

### 14.4 Lightmaps (read from materialsystem.dll sha256 2f26f006)

- Page size: width `scale << 9`, height `scale << 8` (`scale` is `SetFlag`'s byte, initial 1, copied at `BeginLightmapAllocation`), each limited by the hardware's largest texture.
- `ImagePacker` (0x418A0 reset, 0x416A0 add): per-column wavefront starting at -1; the span whose highest column is lowest wins; a block must end above `height - 2`; a failure records the smallest failing width and height and rejects later blocks at least that big in both.
- `AllocateLightmap`: a null material warns; a new material keeps only the last packer and, unless it is the first, gives it a new sort id; its page range starts at the last page; a block that fits no packer starts a new page (new sort id) and widens the range.
- `AllocateWhiteLightmap`: a new sort id when the material changes; the material is told it needs the white lightmap.
- `EndLightmapAllocation`: page count = last page + 1, one more sort id, the dynamic page follows the map pages; the last page is trimmed to a power of two of the rows it holds (stock also limits the aspect by a hardware value; not copied). Page ids -3 to -1 are 1 by 1.
- `UpdateLightmap` with bump images: the image is four blocks side by side (base, three bumps), each `size[0]` wide, 4 floats per texel; each bump channel is scaled by base over the average of the three (0 when the average is 0).
- Not matched: the stock LDR conversion table and the HDR page format (RGBA16161616F). Pages are RGBA8888; colours above 1 are normalised by their largest channel and gamma-encoded (1/2.2).

### 14.5 Tests

- `queuetest` (`build-queue.cmd`, no GPU): command order across chunks, data block stability, retained objects released once and on the game thread, inline and threaded give the same result, the 2-frame lead holds and is counted, no wait when the render thread keeps up, synchronous calls see everything recorded before them, shutdown with frames in flight, 4000-frame randomised stress with releases and synchronous calls, the packer, the layout.
- `drawtest` section 6b: the scene of section 12 drawn through the immediate context, the queued context inline and the queued context on the render thread (3 frames each, plus a static mesh created, drawn and destroyed per frame): same number of sa12 draws, identical pixels, `ReadPixels` through the queue equals a direct read, matrices, camera, viewport and fog read from the game thread equal the shader API's after the frame ran.

### 14.6 Open and risks

- sa12 is now driven from the render thread while the texture library (streaming, `releaseUnusedHandles`) runs on its own threads and the game thread. The test exercises the path; the interplay under load is untested.
- `Uncache` of a material that a queued frame uses is not synchronised.
- `GetFlexMesh` is reported unsupported; `GetDynamicVertexBuffer` and `GetDynamicIndexBuffer` hand out sa12's buffers, which the game would write while the render thread may read them. Morphs, colour correction, deformations, `DrawScreenSpaceQuad`, `BeginBatch` and friends are unsupported as in the immediate context.
- A material with a proxy gets a new variable block at every bind (its variables change each time).
- The front `IMaterialSystem` (BeginFrame/EndFrame/SwapBuffers calling `endFrame` and recording the present) is the next step; `QueuedRenderContext::endFrame` and `queue().recording()` are its hooks.

## 15. Phase 8 status: materialsystem.dll as a drop-in

Delivered in `gthruster64/native/matsys/` (build and test: `build-matsystem.cmd test`, which builds `obj\matsystem\materialsystem.dll` and runs `obj\matsystemtest.exe` in the three render modes).

- `gmod/imaterialsystem.h`: `IMaterialSystem` (slots 0..128), `IMaterialSystemInternal` (129..145) and `IMaterialSystemStub` (129 = SetRealMaterialSystem). The layout is forced by engine.dll, client.dll, studiorender and the shader DLLs, which all call this vtable.
- `material_system.h`, `material_system.cpp`, `material_system_resources.cpp`: the front object, every slot. The slot declarations (`system_slots.inc`, `system_internal_slots.inc`) and the stub forwarders (`stub_slots.inc`) are generated from the header by `gen_system_slots.py` and committed.
- `render_backend.*`: what needs the device, made at the first `SetMode`: texture library, shader system (the stock `stdshader_dx9.dll` and `game_shader_generic_garrysmod.dll` beside the DLL, loaded before the first material because the error material needs its shader), material dictionary, immediate and queued contexts, lightmap system. `GetRenderContext` returns the immediate context in mode 0 and the queued one in modes 1 and 2.
- `dll_main.cpp`: `CreateInterface` serves `VMaterialSystem080`, `VMaterialSystemStub001`, `MaterialSystemHardwareConfig012`, `VMaterialSystemConfig002`, `VEngineCvar004` and what the shader system serves; the data export `cvar`. The front `materialsystem.dll` exports `G64TestedBuilds` (`native\tested_builds.h`), which lists the game build this computer built and tested against (`dll-regroup.md`, "Build lock").
- Frame bracket: `BeginFrame`, `EndFrame` and `SwapBuffers` are commands of the frame being recorded (`RenderContext::beginFrame`, `endFrame`, `present`); `SwapBuffers` publishes the frame.
- `Material::Uncache` synchronises with the queue: `SynchronisedRuntime` drains the queue before a material's shader state is released, unless the caller is the render thread.
- `DrawScreenSpaceQuad` and `DrawScreenSpaceRectangle` are implemented on the render thread from the stock bodies (RVA 0x36230 and 0x72FA0 of sha 2f26f006: clip space corners with the half pixel offset, texel centre UVs, nXDice by nYDice grid).
- `RenderTargetSource::renderTarget` returns the library's `ITexture`; the one conversion to the SDK's declaration is `sdkTexture` in `shader_util.cpp`.
- Mode: queued threaded by default; `G64_MATSYS_MODE` 0 or 1 selects the immediate or the inline queue for debugging. Test hooks: `G64_SHADER_DLL_DIR`, `G64_GAME_ROOT`.

Open items:

Done in round 2 (the material system front):

- KeyValues bridge: `key_values_bridge.{h,cpp}` compiles the SDK's tier1 `KeyValues.cpp` into the DLL (build-matsystem.cmd; tier0 and vstdlib come in through import libraries made from `tier0.def` and `vstdlib.def`; every allocation goes to the game's `g_pMemAlloc` through `game_heap.cpp`, so a tree allocated by client.dll is freed by us and the other way round). `CreateMaterial` reads the tree into a `VmtDoc` (`VmtDoc::append*` keep order and duplicate keys), frees it (stock: the material owns it), creates the manual material and raises its reference count once. `FindProceduralMaterial` looks the name up among the manual materials as stock does: found, the tree is freed and the material returned without a count; new, it is created without one. A second `CreateMaterial` of a name returns the first material (stock does not look; it would list two). The proxies of the .vmt "Proxies" block get their KeyValues from `KeyValuesProxyBridge`.
- Batch path (`BeginBatch`, `BindBatch`, `DrawBatch`, `EndBatch`) in the immediate and the queued context as the stock hardware context (slots 141-144). The queued form keeps the two meshes and makes the dynamic mesh over them at each `DrawBatch`; `QueuedMesh::beginDynamic` keeps its own indices when it is its own index override, as sa12's mesh does.
- `GetFlexMesh` in the queued context: a game-side dynamic mesh, copied into the shader API's flex mesh on the render thread when `SetFlexMesh` is recorded.
- Dynamic vertex and index buffers in the queued context are front objects over game-side memory (`queued_dynamic_buffers.{h,cpp}`): `Unlock` copies the written range into the frame buffer and the render thread writes it into the shader API's buffer; binds carry the twin's position. They return null while the shader API has no dynamic buffers (sa12 today, as the stock path the engine does not use). Tested offline in queuetest with a fake twin and a slow render thread.
- `ShaderDLL004` is served (stock: an empty `CShaderDLL`, zero shaders). `SupportsMSAAMode` asks the shader API. `GetCurrentMaterial` and `GetLocalCubemap` answer from the executor's state on the render thread (or while the inline queue runs) and from the queued context's shadow state elsewhere.
- `UpdateConfig` builds a configuration from the `mat_*` console variables (`system_config.cpp`) and `OverrideConfig` applies the difference in groups: a different video mode goes through `SetMode`; texture settings reload textures; material settings uncache and recache materials, between a queue drain and the system lock. The field-by-field behaviour of the stock functions (0x250f0, 0x1f090) was decoded only in outline.
- The stub is generated from the stock bodies (vtable 0xB71B0): no-ops and constants as stock, and it starts without a real system. Slots the stock answers with its own dummy objects (`CreateMaterial`, the hardware config, texture and material lookups, `GetRenderContext`) forward to the real system once `SetRealMaterialSystem` was called and answer null before.
- matsystemtest builds with the SDK KeyValues and tests a tree built as client.dll builds it against the .vmt material (shader, texture name, flags, pass count, reference counts, drawing), the batch path, config calls, ShaderDLL004 and the stub, in all three modes.

Open items:

- The batch path sends the index data with every `DrawBatch` of the queued context; a reuse of unchanged data would save copies. Its output is not compared pixel by pixel (ReadPixels, below).
- The stock `UpdateConfig` and `OverrideConfig` bodies are not reproduced field by field; the grouping above is the design.
- The stub forwards the slots for which the stock returns a dummy object of its own.
- Morph host: done in `morph_renderer.cpp` over `morph.cpp`, drawn through the render context's mesh path in all three modes and checked against the studiorender CPU flex reference (`matsystemtest`, worst error 0.0033 on 300 vertices and three targets). What the stock code does, from the binary:
  - `IShaderAPI::SetFlexWeights` (shaderapidx9 0x1e4a0) only fills the vertex shader constants from c1024; the context's `SetFlexWeights` forwards to it and does nothing else. The stock queued context makes slots 93 and 159 no-ops.
  - The pass is `CMorphMgr` slots 10 to 12. `AccumulateMorph(list, morph, count, weights)` (four arguments; the old three-argument form with a weight set number was wrong) calls `CMorph::RenderMorphWeights` (0x45EF0), which draws one point per active weight (`MORPH_POINTS`, `TexCoord0` the tile position, `TexCoord1` the four floats) into the 64x64 `_rt_MorphWeight` with the `MorphWeight` shader; a weight is active when its target has data and one of its four floats is 0.001 or more. The end of the pass pushes the 512x512 `_rt_MorphAccumulator`, and for every morph in the list draws one rectangle per run of consecutive vertices of each active target into a 256x256 tile with the `MorphAccumulate` shader (`$delta`, `$sidespeed`, `$deltascale`, `$dimensions`), additively. Each rectangle has `TexCoord0` = (u, v, destination x, y) and `TexCoord1.x` = the target id.
  - `CMorph` slot 3 is `SetMorphFormat` and slot 5 `GetMorphFormat` (the earlier names were wrong); slot 4 hands `SetIntRenderingParameter` 1 to 5 (tile row and column offset, tile size, 2 fields per vertex) to the shaders, 6 to 9 are set per drawn morph (weight tile origin and size).
  - The delta texture holds two texels per vertex (position and wrinkle, then normal; 16 bit, 0x7FFF is zero, scaled by `floatToFixedScale`), the side and speed texture one texel per vertex pair (bytes). The morph builds both on `Unlock`; their layout (a block per target, columns of 256 vertices) is ours, since only our code and the stock shader read it.
  - The deformation stack is in shaderapidx9, not the material system: entries of 0x48 bytes, read oldest first by `GetPackedDeformationInformation`. sa12 has the same now; the capacity (16) is a choice.
  - Not done: the `MorphAccumulate` shader has a second static combo that reads the weights from vertex shader constants (c1024 and up) instead of the weight texture. sa12's constant buffer holds 256 vectors, so that combo cannot run; the shader API keeps the weights `SetFlexWeights` hands it. The test shows the shader code takes the texture combo. The queued context records the pass for the render thread and answers `GetMorphAccumulatorTexCoord` from a list of its own; the stock queued context returns false there, so studiorender with the stock rules never reaches it.
- `VMaterialSystemStub001` forwards every slot to the real system; the stock stub (`CDummyMaterialSystem`) has no-op bodies.
- `ReadPixels` of an imported render target hung because `Textures::Import` never set the resource's format (`DXGI_FORMAT_UNKNOWN` as the copy footprint format made the copy invalid, the list failed to close and the device was removed); fixed, `matsystemtest` asserts the pixels in all three modes under the validation layer.
- Colour correction: `COLORCORRECTION_VERSION_1` is served by `ColorCorrectionService` (lookups as 32 cubed volumes in the four standard texture slots, weights through `ShaderUtil::GetCurrentColorCorrection`). `material_system.cpp` carries one line for it in `interfaceByName`. The stock `ColorCorrection` shader takes its weights from material variables set by the engine, so `matsystemtest` checks the report of the system and that the pass draws and its weights add up; the weight rules are checked against stock by `p7test`.
- Lightmaps: LDR and bumped LDR conversion, integer and float HDR pages and the last page aspect trim follow stock, checked texel for texel against the stock DLL by `lightmaptest` (`build-lightmap.cmd`).

## 16. Material streaming

The first use of a material did all of its work on the thread that asked: the `.vmt` read and parse, the variables, the shader's `InitShaderParams`, fallback chain and `InitShaderInstance`, the first snapshots, and the texture lookups. A flyover into a map with thousands of new materials spent its first frames there. Since this section, that work is a job of the core scheduler and the draw of a material waits for its job instead of the thread.

### 16.1 The job

`MaterialLoader` (`matsys/material_loader.*`) owns the jobs; each `Material` owns a `LoadTicket` (phases Idle, Queued, Running, Done, Cancelled). One job per material does the whole chain: read and parse the file (`MaterialDict::readDocument`), build the variables (`setSource`), and `MaterialShaderRuntime::initialiseMaterial`. Demand loads (`FindMaterial`) run at `G64_LOAD`; hints from the prefetcher also use `G64_LOAD` (the player is waiting for the map); `CacheUsedMaterials` queues every referenced material first and then waits for each, so the jobs run side by side.

`FindMaterial` returns at once. It asks the file source whether the `.vmt` exists (a directory lookup, no read) and answers the error material immediately when it does not; otherwise it returns a `Material` that has not been read. A thread that needs the result (`Material::settle`) takes over a job nobody started and runs it itself, or waits for one that is running. Every accessor that reads what the job writes (variables, flags, shader name, vertex format, precached state) settles first. The identity getters (name, reference count, `loadPending`, `shaderReady`) never wait. A `thread_local` guard keeps the job's own thread from waiting on itself when the shader calls back into the material.

`~Material` cancels the ticket (waiting for a running job), the loader outlives the materials, and the dictionary's tables are guarded by a mutex; materials are destroyed outside it.

### 16.2 What runs where

| Work | Before | Now |
|---|---|---|
| existence probe of the `.vmt` | game thread (read) | game thread (directory lookup) |
| read, parse, `buildVars` | game thread | scheduler worker |
| `InitShaderParams`, fallbacks, `InitShaderInstance`, snapshots of group 0 | render thread, at the first draw | scheduler worker, under the shader system's entry lock one step at a time (16.6) |
| texture lookups (`TextureServices::load`) | game or render thread | scheduler worker (`TextureFront::of` publishes its front with a compare and swap) |
| proxies (`ensureProxies`, `OnBind`) | game thread | game thread, when the material is ready (they can reach Lua; only one thread is inside a Lua state) |
| `VarBlock::capture` | game thread | game thread, only for a ready material |

Mode 0 (the immediate context) stays synchronous: it is the reference for the pixel comparisons.

### 16.3 The stand-in

A material whose job has not ended is bound as the dictionary's hidden material (a `Wireframe` material with `$no_draw`), and its draws are not recorded: the material "appears a frame or a few later". Stock never does this (it loads materials synchronously), so a draw made once is lost: that is why a material from `CreateMaterial` (often drawn once into a render target in the frame that made it) is finished at its first bind instead (`prepareBind` waits for its job, which is only the shader initialisation). sa12 does the same for a draw whose shader is still compiling. A grey stand-in cannot match translucent, additive or alpha-tested materials and would need a vertex format the real material has not announced yet; the error material would be wrong (it is for a file that is not there). Once the material is ready its textures follow the texture library's own rules (the grey stand-in until resident).

The record-time decision is made on the game thread by `shaderReady()`. A mesh requested in the bound material's own format (`GetDynamicMesh` with format 0) after a stand-in bind makes the game thread wait for the job and bind again with the real material, because the format is only known then. Static and dynamic draws of a stand-in bind, `Draw`, `DrawScreenSpaceQuad` and `DrawScreenSpaceRectangle` record nothing and run no proxies.

### 16.4 The extension interface

`G64MaterialSystem001` (`matsys/g64_material_ext.h`, served by `MaterialSystem::interfaceByName`): slot 0 `PrefetchMaterial(name, priority)` (the same as the datacache's `IG64MaterialSystem`), slot 1 `PrefetchTexture(name, priority)`. Both are callable from any thread and return at once. The engine's load hook (`prefetch::ConnectRenderer`, called by the map load before the prefetcher starts) finds the interface in the loaded `materialsystem.dll` and fills `prefetch::g_renderer`, so the names of the map's materials and textures go to the load jobs and the texture library instead of being read as files.

### 16.5 Measured (`build-matstream.cmd`, `materialstreamtest`)

222 real materials of the shaders the draw test covers, all used for the first time in one frame through the queued context with a render thread, on a warm texture library and warm pipelines (so only the material work differs):

| | first frame, game thread | until the first frame executed | until all 222 drawn |
|---|---|---|---|
| synchronous | 22 to 26 ms | 28 to 32 ms | 32 to 38 ms |
| streaming | 0.6 ms | 0.8 to 0.9 ms | 18 to 25 ms (3 frames) |

The test asserts that no `.vmt` read and no shader initialisation ran on the game thread or the render thread during the first frame, that no thread took a job over, that every material was bound as the stand-in and drew nothing in that frame, that sa12 made the same draw calls and the final pixels are byte-identical to the synchronous path, and that six threads asking for the same materials initialise each once; the validation layer reports no errors.

### 16.6 The entry lock during an initialisation

`ShaderSystem::initialiseMaterial` holds the shader entry lock for one step at a time: `InitShaderParams` with the defaults and the fallback chain; `InitShaderInstance`; the shadow pass of group 0 with the translucency and frame buffer queries. Between the first two it starts every texture the material names for a texture parameter and waits for their headers without the lock (`readTextureHeaders`), so the header waits inside `InitShaderInstance` and the shadow pass (`IsTranslucent`, the format) find them read and a draw on the render thread (`drawMesh`) waits at most for one shader call of another thread's material. The material gets its render state complete, in the last step. Each step sets and clears the shader's statics itself, so another thread's call may run between them.

### 16.7 The threaded-mode tint (resolved)

`matsystemtest` drew its flat red material (`$basetexture vgui/white`, `$color [1 0 0]`) as 255,17,14 (corner 255,78,61), whichever thread initialised it; it showed up in the threaded mode first because streaming started the material's textures earlier. Not shared state: the material drew an environment map, an environment map mask and a detail texture it never asked for. The D3D12 constants of the draw were equal in passing and failing runs; the bound textures were `shadertest/shadertest_env`, `shadertest/shadertest_envmask` and `shadertest/detail`, the strings `stdshader_dx9.dll` declares as the defaults of `$envmap`, `$envmapmask` and `$detail`. `Material::buildVars` gave every parameter the file left out its `GetParamDefault` string, so the vars were defined and `InitShaderInstance` loaded them. The reflection varies with the view direction, hence the gradient. Runs passed only while those textures were still the black stand-ins: the test stopped at the first red frame.

Stock (`materialsystem.dll`): `ParseMaterialVars` ends by making each missing parameter `IMaterialVar::Create(material, GetParamName(i))` (RVA 0x10DCC; the var's type is set to undefined at 0x2616F) and never calls `GetParamDefault`; `CShaderSystem::InitShaderParameters` (0x49430) runs `InitShaderParams` and then gives undefined parameters their type's value through a 13-way switch (table at 0x49610) that leaves textures and strings alone. Both are what the material system does now: the catalog keeps each parameter's type (`GetParamType`) instead of its default string. The catalog's lazy read of a shader's parameter list is under a lock, since load jobs on several threads can ask for the same shader first.

`matsystemtest` covers it in every mode: four threads find and initialise 64 flat materials while frames are drawn, and each must draw exactly its colour (0 or 255 per channel) and keep `$envmap`, `$envmapmask`, `$detail` and `$albedo` undefined. With the defaults put back, 56 of 64 are wrong after 1000 frames and the flat material fails in mode 0 as well.

### 16.8 Risks

- `readTextureHeaders` starts the textures of every defined texture parameter after `InitShaderParams`; a shader that leaves one defined and does not load it costs a header read of a texture nobody holds.
- A material prefetched by name gets the texture group "Other textures"; the group the game uses may differ, and the first `FindMaterial` of the real group finds the prefetched one.
- Blocking queries on a fresh material (`GetVertexFormat`, `GetMaterialVarFlag`, `IsTranslucent`, `FindVar`) wait for the job, as the synchronous path did the work; the game thread pays only what it asks for.
- `DrawMesh` keeps a fallback initialisation on the render thread for a material that was never bound through a queued context.
- A file that fails to read or parse leaves a material with no variables that draws nothing.
- A zero-byte `.vmt` counts as missing at the probe.
- `UncacheUnusedMaterials` may drop a prefetched material nobody referenced yet.
