# A3: our own studiorender.dll

Design for a drop-in replacement of GMod x64's `bin\win64\studiorender.dll` (864,592 bytes). Same file name, same interface
(`VStudioRender025`, 53 slots), different inside. The code standard is `CODING_STANDARD.md`; it applies to everything below.

Sources: `docs/gmod-studiorender.md` (stock DLL, cited as **SR**), `docs/materialsystem-rewrite.md` (A2, cited as **A2**),
`docs/gmod-datacache.md` (**DC**), `docs/datacache-rewrite.md` (B2), `docs/fs-rewrite.md` (B1), `core/g64core.h`, `bones.h`,
`dispshadow.h`, `shadowstat.h`, `docs/scouting-notes.md` (model-build, staged vertex fill), `docs/bone-setup-design.md`, and the SDK headers
`istudiorender.h`, `studio.h`, `optimize.h`. Labels: **observed** (read from a binary, header or log), **inferred** (reason given),
**target** (a number we aim for and must measure), **unknown** (section 7).

## 0. Goals and how this design serves them

| Goal | What delivers it |
|---|---|
| Model drawing records in parallel per model batch | `DrawModel`/`DrawModelStaticProp` on the game thread only snapshot (3.4) and reserve an ordered slot; jobs record each batch into a sub-stream of A2's command stream (2.3) |
| Vertex and hardware data laid out for D3D12 buffers | One vertex buffer and one index buffer per (model, LOD, vertex format) instead of one `IMesh` per strip group; base-vertex draws; 16-byte aligned groups (3.3) |
| GPU skinning where stock skins on the CPU | Stock CPU skin/flex paths (SR 4.4: F9F0/210A0, flex 25990/132E0) are replaced: bone-palette re-striping at load makes every group hardware skinned; flex runs through the hardware-morph feature on the GPU (3.5) |
| Flex and morph covered | CPU flex-rule evaluation stays (it is small and must match), delta application moves to the GPU; the CPU path remains as a fallback inside the job (3.5) |
| Game thread never waits on model drawing | No call in 2.4 waits except the four listed direct-path cases; the render thread, not the game thread, waits for an unfinished sub-stream |
| 2x average FPS and 1%/0.1% lows with A2 and B2 | Evidence for the share model drawing has: 13 Dec 2026 session, game thread 29.9 ms per frame, view render 13.6 ms, static props 5.1 ms (scouting-notes, "The user's own session"). The engine-side caller (`CModelRender`, bone setup, lighting in engine.dll) is outside this DLL, so A3 alone cannot give 2x; its exit test is the A3 scopes (6, phase 7) |
| No frame over 50 ms after load | Model build (`LoadModel`) leaves the game thread except a budgeted finish step (4.3); no file read, decode or buffer fill in a frame |

Measured stock costs this design removes (observed, 13 Dec 2026, spawn session): hardware build 40 ms average and 151 ms worst per model,
of which mesh creation 660 ms and material lookup 262 ms per 30 s window; with our staged fill (`meshstage.h`) group fill went from 0.52 to 0.20 ms
per call. The replacement does the fill once, off the game thread, into the final layout.

## 1. Scope: what we serve and who calls it

### 1.1 Exports and interfaces served

Exports (SR 1.1): `CreateInterface` and the data export `cvar` (8 bytes, the tier1 `ICvar*`). Nothing else.

| Interface string | Object | Slots | Callers |
|---|---|---|---|
| `VStudioRender025` | `StudioRenderContext`, one object, single inheritance from `IAppSystem` | 53: 0-4 IAppSystem, 5-46 SDK `IStudioRender`, 47-51 GMod-only, 52 scalar deleting destructor | engine.dll (main), client.dll (47-51 only here), server.dll (holds the pointer; no slot call found), GameUI, vgui2, tools |
| `G64StudioRender001` | **ours**, section 4.3 | n/a | B2 only (stock never asks for the name) |

Slot-level facts we keep exactly (SR 2): overload order of `SetAmbientLightColors` (slot 16 `const Vector*`, 17 `const Vector4D*`); slots 47
`SetModelMaterialOverride(IMaterial*)`, 48 `ForcedMaterialOverrideByIndex(idx, IMaterial*, bool)`, 49 `ResetMaterialOverridesByIndex()`,
50 `SetRenderMeshCount(n)`, 51 `SetRenderMesh(idx, IMesh*, IMaterial*, const VMatrix&)` (names inferred, bodies observed); slot 33 reads the global override
only while the previous override type is `OVERRIDE_NORMAL`. A static_assert on the vtable size (53) ends the header, as A2 does.

### 1.2 Interfaces we request (SR 5)

`VEngineCvar004`, `VMaterialSystem080` (A2, **required**), `MaterialSystemHardwareConfig012` (A2, **required**), `VStudioDataCache005` (B2, **required**; its only
call is `CacheVertexData`), `MDLCache004` (B2; slots 10 and 11 from `GetMaterialListFromBodyAndSkin`), `G64MaterialSystem001` (optional: without it A3 runs in direct mode, 2.5).
Stock also asks for ~25 more names that SR 5 shows are connected but never called (vgui, input, network, p4, sound emitter...). We ask for none of them. Connect returns 0 and logs
the stock message unless the three required ones answer.

### 1.3 Who calls what (SR 6, refined by phase 1 traces)

- **engine.dll** (`CModelRender`): `LoadModel`(10), `UnloadModel`(11 is called by B2), config and view state (13-23, 27, 28), `DrawModel`(29, x2), `DrawModelStaticProp`(30, x3),
  decals (31, 34-36), shadows (32, 39, 40), lighting (37, 38), `ComputeModelLod`(41), material lists (44, 45).
- **client.dll**: 13, 16, 18, 20-23, 27-30, 33, 43 and the GMod slots 47-51 (4/5/1/1/1 sites).
- **studiorender internals**: nobody else calls the DLL. `DrawModelArray`(46) and slots 5-9, 11, 12 had no call site in the scan; treated as required.
- The per-slot caller table is **unknown** until phase 1; SR 6 lists minimums only (the scan misses long argument setups).

## 2. Architecture

### 2.1 Files

New directory `gthruster64/native/sr/`; one target `sr.vcxproj` in `native.vcxproj`. Imports only KERNEL32, tier0, vstdlib (as stock); `g64core.dll` is loaded by full path as A2 does.

| Module | Files | Responsibility |
|---|---|---|
| Entry | `sr_main.cpp`, `sr_factory.cpp` | `CreateInterface`, `InterfaceReg`, `cvar`, Connect/Init order, `DllMain` (no work) |
| Layout headers | `gmod/studio_gmod.h`, `gmod/istudiorender_gmod.h` | GMod-layout `studiohdr_t`, `mstudiomodel_t` (0x94), `mstudiomesh_t` (0x74), `mstudioeyeball_t` (0xAC); `static_assert`s on size and `offsetof` |
| Readers | `mdl_view.h/.cpp` | bounds-checked reads of .mdl, .vvd, .vtx by explicit offset (never by pointer members) |
| Model build | `model_prepare.cpp`, `model_restrip.cpp`, `model_pack.cpp` | CPU part of `LoadModel`, worker-safe, no front-object calls (3.2, 3.3) |
| Model publish | `model_finish.cpp`, `model_materials.cpp`, `model_unload.cpp` | materials via A2, geometry creation, `studiohwdata_t` publication, epoch unload |
| Context | `context.cpp`, `context_block.cpp`, `lighting.cpp` | the 53 slots on the game thread, `ContextBlock` versioning, `ComputeLighting*`, ambient and local lights |
| Request | `draw_request.cpp`, `lod.cpp` | `DrawModel`/`StaticProp` front half: snapshot, LOD, bind tokens, ordered slot (3.4) |
| Recording | `draw_record.cpp`, `eyes.cpp`, `flex.cpp`, `decals.cpp`, `shadows.cpp` | job bodies that write a sub-stream |
| Direct path | `draw_direct.cpp`, `debug_draw.cpp` | immediate recording for the cases in 2.4 |
| Extension | `ext_interface.cpp`, `cvars.cpp` | `G64StudioRender001`; `studio_queue_mode`, `r_hwmorph`, `r_randomflex` and every other ConVar of SR (census, phase 1) |

Tests: `sr12test.cpp` (layouts, readers, build, record), `sr_stress.cpp` (job order and delays), `sr_corpus.cpp` (all models of the VPKs), built by `build-tests.cmd`.

### 2.2 Ownership and lifetimes

| Object | Owner | Rule |
|---|---|---|
| `StudioRenderContext`, `ContextBlock` (immutable copy of ambient cube, lights, modulation, override state, config bits) | game thread | a setter marks the block dirty; the next draw publishes a new block from the frame arena (about 1.2 KB, only when changed). Blocks are freed with their frame |
| `ModelData` (CPU build result), `GeometryHandle`s, the `studiohwdata_t` | created by a worker (prepare) and the game thread (finish); owned by the `studiohwdata_t` that B2 holds | read-only after publication. `UnloadModel` never frees at once: it queues the object on the epoch list and frees it when A2 reports `completedFrame >= lastUseFrame` and no job holds a pin (2.2.1) |
| `DrawRequest` and its copies (bones, flex weights, info) | frame arena (A2 `LockRenderData`-style memory) | written by the game thread before the slot is published; read by exactly one job; freed with the frame |
| Decal lists (`StudioDecalHandle_t`) | game thread owns the handle; per-list state is touched by one job at a time (a ticket counter) | `AddDecal` copies its arguments and orders after earlier draws and decals of the same list (3.6) |
| Sub-stream chunks | A2's chunk pool | written by one job, read by the render thread, freed with the frame |

2.2.1 **Pins.** `DrawModel` increments `model->framePin` (plain integer, game thread) and puts the model on the frame's pin list; the list is drained when the render
thread has finished the frame. A job never touches a model that is not on a pin list of a frame that has not completed.

### 2.3 Threads

| Thread | Does | Never does |
|---|---|---|
| Game thread | all 53 slots, snapshot, LOD, bind tokens (proxies run here, A2 3.5), ordered-slot reservation, finish step of model build, decal handle bookkeeping | read a file, decode, fill a vertex buffer, skin, flex, wait for a job or the render thread (except 2.4) |
| Job workers (`g64core`) | `G64_FRAME`: record sub-streams (batches of 16 requests); `G64_LOAD`: model prepare and pack for a visible model; `G64_STREAM`: prefetch builds | touch a front object of A2 other than through the sub-stream writer; call proxies; call shader code; call `IMaterial` virtuals |
| Render thread (A2) | executes sub-streams at their slot; when a slot is unfinished it calls `Wait(counter, G64_FRAME)`, which runs queued record jobs itself | |

Names: `ProfNameThread` is the core's; our scopes are `sr.request`, `sr.record`, `sr.wait`, `sr.prepare`, `sr.finish`, `sr.morph`.

### 2.4 Synchronisation points

| # | Point | Why | Control |
|---|---|---|---|
| T1 | Render thread waits for an unfinished slot | jobs are behind | counted; the thread helps run jobs; expected rare because a frame is published only after its last `DrawModel`, and workers started recording at the first request |
| T2 | Direct-path calls: `STUDIORENDER_GENERATE_STATS` (0x8000), `ACCURATETIME` (0x10, brackets A2 `Flush(true)` as stock), render-mesh override (`SetRenderMeshCount > 0`, client.dll x1 site), `drawEntities` 2 and 3 (bone and hitbox debug), wireframe | the caller wants results back, or the draw uses a front `IMesh` that only the game thread may touch | recorded on the game thread in order; counted per cause; none is on the normal gameplay path |
| T3 | Legacy synchronous `LoadModel(hdr, vtx, hwdata)` | the stock contract; datacache stock and tools call it | prepare and finish inline, counted. B2 uses the split API (4.3) and never reaches it |
| T4 | `UnloadModel` | stock frees at once | never waits: epoch list (2.2) |
| T5 | `AddDecal`, `DestroyDecalList`, `AddShadow`, `ClearAllShadows` | stock queues them in queued mode | ticketed per list (3.6); no wait |

`ComputeLighting*`, `ComputeModelLod`, `GetNumLODs`, `GetLODSwitchValue`, `GetPerfStats`, `GetMaterialList*`, `GetTriangles` are pure reads on the game thread. `LockFlexWeights` and
`LockBoneMatrices` return arena memory (A2 `LockRenderData`, SR 2.2 slots 20, 22), no sync. `SetLODSwitchValue` stock brackets with matsys Lock/Unlock (slots 102/103); ours is a plain store
into the model's switch table (read by jobs only through the request's copied LOD), so it takes no lock.

### 2.5 Modes

`sr_mode` (internal, default 2): 2 = parallel sub-streams; 0 = direct (every draw recorded on the game thread through the A2 front context, the stock shape); this is
the offline single-thread test mode and the automatic mode when `G64MaterialSystem001` lacks the sub-stream API (stock materialsystem loaded). Mode 0 and 2 share all code below `draw_record.cpp`:
a job body is the same function the game thread calls inline in mode 0 (the pattern of A2 4.1).

## 3. Data layouts

### 3.1 What must match GMod exactly (callers read it by offset)

| Struct | Rule | Evidence |
|---|---|---|
| `StudioRenderConfig_t` 0x38, `DrawModelInfo_t` 0x1F0, `DrawModelResults_t` 0x78 (count at 0x68), `ColorMeshInfo_t` 0x28, `LightDesc_t` 0x58, `model_array_instance_t` 0x30 | identical to the SDK x64 compile | SR 3.1-3.6 |
| `studiohwdata_t` 0x18, `studioloddata_t` 0x30, `studiomeshdata_t` 0x10, `studiomeshgroup_t` 0x48, `StripHeader_t` 0x1B packed | same sizes and offsets. Engine reads only `m_RootLOD`, `m_NumLODs`, `m_pLODs[].m_SwitchPoint/numMaterials/ppMaterials/pMaterialFlags`, `m_pHWMorphDecalBoneRemap` (inferred from the 12 engine sites; see Q4). We fill the mesh-data subtree with our own pointers in the same fields, and a debug build poisons it (7.3) | SR 3.5 |
| `.mdl` structs | **GMod keeps the 32-bit on-disk strides**: `mstudiomodel_t` 0x94, `mstudiomesh_t` 0x74, `mstudioeyeball_t` 0xAC, `studiohdr_t::studiohdr2index` at 0x190. `mdl_view` reads every .mdl field by an explicit offset constant with a bounds check; no SDK struct with pointer members is used | SR 3.8 |
| `StripHeader_t` and the .vtx tree | read from the file by offsets of `optimize.h` (packed, no padding) | SR 3.5 |
| Mesh group flags | 1 flexed, 2 HW skinned, 4 delta flexed (kept in `studiomeshgroup_t::m_Flags` because B2 and tools read them) | SR 3.5 |

### 3.2 `ModelData`: the CPU build result (worker-owned until published)

One per model, built by `PrepareModel(hdr, vvd, vtx)` from three read-only inputs and no front object:

- `lods[]`: for each LOD from `rootLOD` up, `groups[]` (one per VTX strip group): vertex range, index range, strips (index offset/count, bone map offset/count, flags), the
  group's `MESHGROUP_*` flags, material slot (mesh index and skin-ref slot), decal bone remap.
- **Vertices**: the vvd after its fixup table (B2 delivers the flattened array and the tangent block, DC 3.3), re-ordered so every group's vertices are one contiguous run, with the .vtx
  vertex-to-mesh-vertex index applied once. Canonical form `G64ModelVertex` (48 bytes: float3 position, float3 normal, float4 tangent S, float2 uv, 4 x u8 bone index, 3 x float weight packed to 16-bit unorm on pack) lives only until packing.
- **Bone partition** (the re-striping that replaces CPU skinning, 3.5): per group, a bone palette of at most `hwMaxBones` (53, from the hardware config; DC/SR 4.1 note `0x34` as the
  last valid slot) and strips split so each strip uses one palette. Output: per strip a `BoneMap` (palette slot to model bone) and a flag whether it is the identity map.
- **Flex tables**: per mesh, `mstudioflex_t` ranges flattened to `FlexDelta { u32 vertex; u16 flex; u16 pad; float3 dPos; float3 dNormal; }` sorted by flex, per-vertex first/last entries; `flexrules` kept as the .mdl's own bytes (evaluated by `flex.cpp`).
- **Eyes, decal geometry sources**: eyeball records (stride 0xAC) and the per-LOD vertex data decals need (positions and bone weights stay in `ModelData`; decals read it).
- Bytes: positions and normals of one model are kept (decals, ray tests, `GetTriangles` need them); a model with 236,000 vertices (observed in the 13 Dec spawn session) costs
  about 11 MB in canonical form, so `ModelData` drops the canonical array after pack and keeps a compact 28-byte `DecalVertex` run (position, normal, bones) only for models that receive a decal.

### 3.3 GPU layout (what A2/A1 receive)

`GeometryDesc` per **(model, LOD, vertex format)**:

```
vertexFormat   VertexFormat_t flags exactly as the material's shader requests (stock formats: 0x41087 / 0x51087 family, compression on, stride 32 observed in play)
vertexStride   from the format
vertexData     groups back to back (no padding between groups: draws use a base vertex, so no start needs an alignment); the vertex part ends padded to 16 bytes
indexData      u16 indices, each range local to its own vertex run (base-vertex addressing)
ranges[]       { baseVertex, firstIndex, indexCount, palette, weightClass }, one per bone palette of a group (phase 2, section 10)
```

- **One vertex buffer and one index buffer per geometry**, created through the A2 extension (4.1 X5) as a placed resource in A1's default heap, 64 KiB pool aligned. Stock makes one `CMeshDX8` per group
  and sets `IMesh::SetPrimitiveType` and `Draw(first, count)` per strip; ours draws with `DrawGeometry(handle, baseVertex, firstIndex, indexCount, primitive)`, so one bind of the buffers serves the whole model.
- **Format per group** = union of the formats of every material the group can use across all skin families (what stock computes in `R_StudioCreateStaticMeshes`). A model whose skins give two different unions gets two geometries; a prop
  with one material has one. Material formats come from A2 on the game thread in `FinishModel` (4.3), after which packing runs on a worker.
- **Compressed vertices**: stock refuses *input* vvd with compressed vertices (`ERROR: model verts have been compressed`, SR 3.9); the *GPU* format is compressed by default. Packing writes the compressed
  form directly (normal and tangent packed in one dword as `CompressedUserData` does, SR scouting) into ordinary memory, never write-combined memory, which is what the `model_staging` patch measured as the fix (0.52 to 0.20 ms per group).
- **Only LODs from `m_RootLOD`** are built, as stock. `m_NumLODs` and `m_RootLOD` in `studiohwdata_t` are the stock values.
- Residency: a geometry is created resident (uploaded by A2's service mailbox; A2 X5). A draw of a not-yet-resident geometry is skipped by the render thread (`ready` flag), which cannot happen for published models because
  B2 publishes the `studiohwdata_t` only after the finish step reports the uploads queued *and* A2 reports them resident (4.3).
- Not done: mesh shaders, indirect draws, GPU culling. A1 has none of them yet; this layout does not prevent them.

### 3.4 `ContextBlock` and `DrawRequest`

`ContextBlock` (immutable, frame arena): `StudioRenderConfig_t` (0x38), the flag byte (bits: hw morph enabled etc.), eye view target, view origin/right/up/plane normal, ambient cube (6 x Vector4D),
local lights (count + 4 x `LightDesc_t`), colour and alpha modulation, forced override material and type, the 32 by-index overrides with flags, render-mesh count (always 0 on the parallel path), `studio_queue_mode` and `r_hwmorph` values at frame start.
Stock copies the whole 0x4C8-byte `StudioRenderContext_t` per queued draw; we copy it once per change.

`DrawRequest` (frame arena, 16-byte aligned): `model*` (pinned), `ctx*`, flags, resolved `lod`, `skin`, `body`, `hitboxSet`, origin, `numBones` + `bones*` (48-byte matrices, a copy unless `IsRenderData`),
`numFlex` + `flex*`, `flexDelayed*`, `decalList`, `decalTicket`, `binds*`/`numBinds` (one `BindToken` per material slot the selected body/skin will use), `ColorMeshInfo*` (or null), `OrderedSlot*`.
Only the fields of `DrawModelInfo_t` the job needs are copied (about 120 of its 0x1F0 bytes); `m_pClientEntity` is **not** copied: it is proxy data and only the game thread uses it (4.1 X3).

### 3.5 Skinning and flex without the CPU

| Case (stock path) | Ours |
|---|---|
| HW-skinned, not flexed (normal props, players): `12580` -> `11400`, one `LoadBoneMatrix` per bone state change per strip | `SetBonePalette` once per draw (all `numBones` matrices, one copy into the constant ring), then `SetBoneMap` per strip only when the map differs from the previous strip's (3.2 makes most models a single identity map) |
| Group not flagged HW-skinned, or more bones than the hardware slot count: `F9F0` + `210A0` (scalar CPU skin and light into a dynamic mesh, refused above 0x8000 vertices) | re-striped at prepare (3.2) so the HW path applies. Lighting is the shader's (`VertexLitGeneric` already lights per pixel/vertex from the ambient cube and local lights set by `ContextBlock`). The CPU path stays only for debug draws (T2) |
| Flexed, hardware morph available (`r_hwmorph`, hwconfig slot 57; stock `13B30`/`12CA0`, `BindMorph`, `GetFlexMesh`) | the stock hardware-morph feature, evaluated on the GPU: the job runs the flex rules (CPU, same code as stock `R_StudioFlexVerts` weight stage), uploads the weight vector, and records `MorphAccumulate(flexTableHandle, weights, targetSlot)`; A2's `CMorphMgr`/`IMorph` serve the bind and A1 runs the accumulate as a compute pass into the morph target the stock shaders already sample. The exact data path (vertex texture or stream-out) is Q9 |
| Flexed, shader without a morph combo, or morph unavailable (stock `25990`, `132E0`) | CPU flex in the job, only for flexed vertices, same operation order as stock, output into a dynamic mesh in the sub-stream arena (2 passes: base and flexed) |
| Eyes (`0FFC0`, `24ED0`, `261C0`, `$eyeorigin`, `$irisu`, `$glint`) | job-built dynamic mesh (small), same arithmetic; `_rt_eyeglint` regeneration (`24B30`, `BeginFrame`) stays game-thread (a procedural texture, A2 5.4) |
| Debug (wireframe, normals, tangent frame, bones, hitboxes) | direct path (T2) |

Bit-exactness: CPU paths keep stock arithmetic and order. GPU morph and GPU-side skin differ in the last float bit; the tolerance is in 5.2.

### 3.6 Decals and shadows

`AddDecal(handle, info, ray, decalMaterial, radius, body, noPokethru, maxLODToDecal)` copies its arguments (ray as 3 vectors, as stock's `CMemberFunctor14`) into a per-list ordered op log;
the list's ticket counter orders ops against draws: a draw request carries the ticket at call time, and the job applies ops up to that ticket before recording the decal pass (this is the ordering stock's queue gives).
Decal vertices (`R_StudioAddDecal` equivalent, up to `maxDecalsPerModel`, 255 unique meshes limit and message kept) are built on the job from `DecalVertex` runs and cached per list; a decal pass is a dynamic mesh in the sub-stream.
`DrawStaticPropDecals`/`DrawStaticPropShadows` (slots 31, 32) take the same route. Projected shadows (`AddShadow`, `ClearAllShadows`, slots 39, 40) keep a per-frame shadow list on the game thread (as stock) and the job records the second
(flashlight/shadow) pass of each model. The stock error `Cannot call ...AddShadows w/ proxies in queued mode!` is kept for the same input.

## 4. How A3 plugs into A2, B1 and B2

### 4.1 What A3 needs from A2 (the `G64MaterialSystem001` v2 extension; each item is an A2 phase 5 task)

| # | Need | Contract |
|---|---|---|
| X1 | `ReserveOrdered(n)` | game thread; returns `n` placeholder commands inserted in order in the open frame buffer; the render thread executes a placeholder after the slot is filled, else T1 |
| X2 | `OpenSubStream(slot)` / `Close` | any worker; a writer over the same command table as the front context (`Record<Cmd>`), private chunks from a lock-free pool, `Close` is the release store that fills the slot. A sub-stream executes inside a **state scope**: the back context saves and restores matrix stack tops, current material, bone weight count and bone map, colour and alpha modulation, depth/cull state it overrides |
| X3 | `PrepareBind(IMaterial*, void* proxyData) -> BindToken` | game thread; runs proxies and publishes the `VarBlock` exactly as `Bind` records it (A2 3.5); a sub-stream command `BindToken(token)` binds without touching a front object |
| X4 | Front-state getters for LOD | `ComputePixelWidthOfSphere(origin, 0.5)` and viewport are answered from the front shadow (A2 4.4); no sync |
| X5 | `CreateGeometry(desc, blob)` any thread -> handle; `DrawGeometry`; `ReleaseGeometry` | the blob is moved in; creation goes through the render thread's service mailbox (A2 4.3), not the frame buffer; `IsResident(handle)`; release is epoch-deferred. A1 supplies the buffer suballocation |
| X6 | `SetBonePalette(count, src)`, `SetBoneMap(offset, count)`, `MorphAccumulate(...)`, `DrawDynamicFromChunk` | sub-stream commands; palette copy goes to the constant ring on the render thread |
| X7 | `CompletedFrame()`, `FrameOfRecording()` | cheap atomics; the epoch rule (A2 3.2) extended to A3's pins |
| X8 | `AllocFrameData(bytes)` | thread-safe bump allocation in the current buffer (render data, dynamic vertices) |

If X1-X6 are absent (stock materialsystem, or A2 before phase 5) A3 selects mode 0 and everything still renders, in the stock shape.

### 4.2 Calls A3 still makes on the game thread

`FindMaterial` (in `FinishModel` only), `GetRenderContext` pairs (`BeginRender`/`EndRender`) in direct-path calls, `IMaterial` getters for the material-info cache built at publish time
(translucency, `$treesway`, `$translucent_material`, alpha test, vertex format), `Lock` (never). Material info is read at publish and refreshed on A2's release/restore callbacks, so jobs never ask a material.

### 4.3 The split `LoadModel` (B2 contract) and the stand-in

`G64StudioRender001`:

```
PrepareModel(const PrepareDesc* {hdr, vvd, vtx, rootLOD, name}, G64Counter* done) -> ModelBuild*   // any thread; submits G64_LOAD jobs; no front objects
FinishModel(ModelBuild*, studiohwdata_t* out, uint64_t budgetTicks) -> {Pending, Ready, Failed}    // game thread; resolves materials (A2 FindMaterial, PrefetchMaterial already warmed them), fixes formats, queues pack jobs and geometry creation; returns Pending when over budget
CancelModel(ModelBuild*)                                                                           // drops a build whose handle was flushed
```

`Ready` means every geometry reports `IsResident`. The stock entry `LoadModel` = Prepare + inline Finish (T3). **Stand-in**: while a model is `Pending` B2 returns null from `GetHardwareData`
(engine sites tolerate it, scouting 6); A3's `DrawModel` returns early on a null or empty `studiohwdata_t` as stock does (SR 4.1 step 1). The model is therefore invisible for the frames the build takes, a few at most with prefetch.
We do not draw a placeholder box: it would show geometry the Lua/engine never asked for.

### 4.4 B1 and files

A3 reads no file. B2 hands it memory (SR 5 shows the data cache is the only file path). A3's one filesystem use is none; the shim of phase 1 records that.

## 5. Compatibility risks and the detectors that catch them

### 5.1 The conformance harness

Same shape as A2 7 and `conform/`: a recording proxy at three boundaries, a trace, a replay with a difference report, a self test with mutated fakes.

1. **Caller side**: wrap `VStudioRender025` (53 slots, every argument and return, thread id, frame number); deep-hash `DrawModelInfo_t`, `DrawModelResults_t` after return, bone arrays, flex arrays.
2. **Downstream side**: wrap A2 (`IMatRenderContext`, `IMesh`) between stock studiorender and stock materialsystem; per `DrawModel`, record the sequence and reduce it to **draw intents**:
   `{ material name, shader flags, vertex format, number of bone weights, bone palette content hash after remap, index list as (vertex position, normal) world-space hashes, colour/alpha modulation, light set, override material }`. The
   intent hash is computed by the harness by skinning the drawn triangles on the CPU from the recorded vertex data and bone matrices, so it is independent of how many buffers, base vertices or palette uploads each side used.
3. **Build side**: wrap `LoadModel`; hash per group the locked vertex bytes (per vertex format) and index arrays, and walk the resulting `studiohwdata_t` field by field.

Traces come from the shim the launcher installs (stock `studiorender_stock.dll` beside it, as A2 7.1), on the same five maps and three servers as A2, plus offline scripted scenes (every model of the VPKs drawn in a grid). Replay against ours with a fake host that has the same files.

### 5.2 What is compared

| Layer | Compared | Tolerance |
|---|---|---|
| Interface returns | every non-void return and every out-parameter (`DrawModelResults_t::m_nLODUsed`, `m_flLODMetric`, `GetNumLODs`, `ComputeLighting` outputs, `GetMaterialList*`, `GetPerfStats`) | exact, floats bit-equal for CPU math |
| Build | per-group vertex and index content, `studiohwdata_t` walk | exact positions/uvs; packed normals within 1 unit of the packed integer |
| Draw intents per frame | multiset equal per model draw; order of draws equal; per intent, vertex hash after skinning | CPU paths: bit-equal. GPU skin/morph paths: world-space vertex error below 1e-4 of the model radius |
| Pixels | scripted scenes through A2 over A1 | A2's rule: 1/255 in 99.99 % of pixels, the rest listed by region |

### 5.3 Risks and detectors

| Risk | Detector |
|---|---|
| Wrong slot index or count (47-51, the 53-slot vtable, overload order) | `sr12test` layout asserts; trap-stub build logs every slot index; slot coverage matrix from traces: a slot called in a trace but not implemented fails the replay |
| 32-bit .mdl strides (0x94, 0x74) or a wrong offset in the reader | `sr_corpus`: walk every .mdl in the VPKs with `mdl_view`, assert every offset+count*stride lies inside the file and the sums of mesh vertices equal the .vvd/.vtx counts; the build comparison (5.2) fails on the first model with two meshes if a stride is wrong |
| Context state the job needs but the snapshot lacks (`SetColorModulation` between calls, lights, override material, `ForcedMaterialOverride` type latch, model matrix state) | two tests: **mutate-after-return** (the harness overwrites the caller's `DrawModelInfo_t`, bones, flex, light arrays and the context immediately after each call; any change in intents is a read-after-return) and **random job order** (`sr_stress` shuffles job start order and delays 0-2 ms; intents must be equal) |
| Lifetime: `UnloadModel` or B2 eviction while a job or the render thread still reads | pin and epoch (2.2.1); debug build poisons freed `ModelData`/geometry with `0xDD` and every job checks the model's generation tag at start; stress test calls `UnloadModel` on a model drawn in the previous frame |
| Engine or client reads inside `studiohwdata_t` beyond what we fill | debug build fills the mesh-data subtree with poison pointers; a trace replay that faults names the field; REA scan of engine.dll/client.dll/hlmv for loads at the `studioloddata_t`/`studiomeshgroup_t` offsets (Q4) |
| Proxy order and entity access (proxies run at record time with `m_pClientEntity`) | proxies run in `PrepareBind` on the game thread in draw order; the trace carries `OnBind` order and the entity id; replay compares |
| Decal and shadow ordering | decal vertex hashes per list per frame in the trace; ticket test where `AddDecal` and `DrawModel` alternate in 1,000 random sequences against a sequential reference |
| GMod-only behaviour: global material override (`7EE600`), 32 per-index overrides, render mesh | scenes that call 47-51 in recorded order; Q1 until the semantics are proven; the direct path is the oracle |
| Cvars missing (`studio_queue_mode`, `r_hwmorph`, `r_randomflex`, the rest of the census) | census diff of registered names against stock (A2 3.10 approach) |
| GPU flex/skin differs visibly from CPU | pixel compare on a flexed-face scene and a high-bone-count scene; the CPU fallback is selectable per material and is the oracle |
| `DrawModelResults_t` fields only filled in direct mode | the trace shows which fields the engine reads after a queued stock call; ours fills exactly those on the parallel path (stock queued mode writes `m_nLODUsed` and `m_flLODMetric` only, SR 4.1) |
| Startup order (`Connect` fails without matsys, hwconfig, data cache; factory order) | init-order test with a fake host, including `Disconnect` then `Connect` again |

Conformance runs offline; no test launches the game.

## 6. Phases

Sizes: new C++ lines (not counting tests) and engineer-weeks for one engineer who knows the code base. A3 starts after A2 phase 4 (mode 0 material system complete) and its parallel phases need A2 phase 5.
B2 phase 4 and A3 phase 5 are the same integration point.

| # | Phase | Delivers | Offline test that ends it | Size |
|---|---|---|---|---|
| 1 | **Recording shim, layouts, census.** Wrapped `VStudioRender025`, downstream A2 proxy with the intent reducer, `gmod/studio_gmod.h`, `mdl_view`, the cvar census, trace corpus from stock, REA of Q1-Q6 | slot tables, layout asserts, traces on 5 maps and 3 servers | self test with mutated fakes (each mutation reported on its own slot); `sr_corpus` walk passes on every VPK model; corpus replays against the shim with 0 differences | 3.5 kLOC, 3 weeks |
| 2 | **Model build, synchronous.** `model_prepare/restrip/pack`, `model_finish`, materials, `studiohwdata_t`, unload, CPU geometry into A2 static meshes (no merged buffers yet) | `LoadModel`/`UnloadModel` complete, stock-shaped meshes | build comparison (5.2) on every model of the VPKs, all LODs; compare time per model against the 40 ms stock average | 8 kLOC, 6 weeks |
| 3 | **Direct draw path.** All 53 slots, context, lighting, LOD, `DrawModel`, `StaticProp`, bones/palette, eyes, decals, shadows, flex on CPU, debug draws, slots 47-51 | mode 0 studiorender: complete interface | draw-intent equality on all recorded scenes; sa12test scripted frame pixel-equal; init-order test | 10 kLOC, 8 weeks |
| 4 | **Parallel recording.** `ContextBlock`, `DrawRequest`, ordered slots, sub-streams, batching, pins and epoch unload, ticketed decals, mode 2 default; needs A2 phase 5 X1-X4, X7, X8 | game thread no longer records strip draws | mode 0 and 2 give identical intents and pixels; mutate-after-return and random-order tests; `sr_stress` 1,000 frames; slow-frame report shows no wait outside T1-T5 | 4 kLOC, 4 weeks |
| 5 | **Async build handshake.** `G64StudioRender001` Prepare/Finish/Cancel, budgets, stand-in rule, `IsResident` handshake, `PrefetchMaterial` use; with B2 phase 3 | model build leaves the game thread | synthetic spawn scene (200 models in one frame) with fake B1 delays: no frame over 50 ms, models appear in order of readiness, `FinishModel` stays within budget | 3 kLOC, 3 weeks |
| 6 | **Merged GPU layout and GPU skin/morph.** `GeometryDesc`, base-vertex draws, `SetBonePalette/SetBoneMap`, re-striping, `MorphAccumulate`, CPU fallbacks selectable; needs A2 X5, X6 and A1 compute | stock CPU skin/flex paths unreachable in normal play | vertex-hash intent tolerance (5.2); pixel compare of flexed-face and 150-bone scenes; draw-call count and buffer-bind count per model against stock | 4 kLOC, 4 weeks |
| 7 | **Bring-up and tuning.** Switch `studiorender_rewrite` (off until the checks pass), batch size and budget tuning, first in-game runs (the user runs the game, we log and fix) | | gate: A3 scopes (`sr.request` per draw, `sr.wait`) in the slow-frame report against stock on the same maps; no frame over 50 ms after load on five maps; 1%/0.1% lows recorded | 2 kLOC, 3 weeks plus in-game rounds |

Total about 35 kLOC and 31 engineer-weeks; phases 2 and 3 can run in parallel after phase 1 (they share `mdl_view` and the layout headers).
The per-draw game-thread cost target is **3 us or less** (target, stock figure to be taken from the phase 1 shim; estimated, not measured).

## 7. Open questions and how each is resolved

| # | Question | Resolution |
|---|---|---|
| Q1 | Semantics of slots 47-51 and global `7EE600` (SR 7.1, 7.12): who clears the global, whether the by-index overrides act per mesh index or per material slot, the roles in slot 51 | **Settled for studiorender.dll by REA in phase 2 (section 10.1)**: the by-index overrides act per texture index, the flag byte of slot 48 is the override type, nothing but slot 47 writes the global and `47(null)` clears it. The client side (who calls with what, in which order) is still to be read from the trace; the semantics we must implement do not depend on it |
| Q2 | Is `GetCallQueue` ever non-null in play and what is `studio_queue_mode`'s default? (A2 says stock queued rendering is off) | Phase 1 trace: callers of `GetCallQueue` and the cvar value in a session; if stock never queues, our parallel mode has no stock behaviour to copy and the direct-mode trace is the oracle |
| Q3 | Meaning of hwconfig slots 8, 17, 41, 57, 65, 66 (SR 4.5, 7.4); GMod's table has 78 entries | REA of the materialsystem hwconfig vtable bodies (A1's `gmod-vtables.md` section 7 has the table); behaviour pinned by trace of returned values |
| Q4 | Does engine, client or tools read `studiohwdata_t` below `studioloddata_t` (`m_pMeshData`, groups, `m_pHWMorphDecalBoneRemap`)? | REA scan for loads at those offsets through the pointer returned by `GetHardwareData`; poison-fill replay (5.3) is the backstop |
| Q5 | `mstudiomesh_t` fields beyond 0x20, `studiohdr_t` beyond 0x190, which pointer members are 32-bit slots (SR 7.2) | REA of `121A0`, `04570`, `250A0`; `sr_corpus` invariants; layout compile with `/d1reportSingleClassLayout` as `sa12/layout.cpp` does |
| Q6 | Material pick (`045F0`) and the order of `Bind` relative to strips (SR 7.3); `$treesway`, `$frame`, `$AlphaTestReference` handling | REA of `045F0`; downstream trace order; the intent record includes bind order |
| Q7 | The 7.5 MB `CStudioRender` object: decal pool layout and limits (SR 7.5) | REA of `05260`, `5E500`, `5EA10`; only limits and error strings matter, the layout is private |
| Q8 | Callers of `DrawStaticPropDecals`, `DrawStaticPropShadows`, `DrawModelArray` (SR 7.10) | traces; if none appears in five maps they are implemented on the direct path only |
| Q9 | Stock HW morph data path (`13B30`, `12CA0`, `GetFlexMesh`, `BindMorph`): vertex texture, stream-out, or both; which shaders have the morph combo | REA of `12CA0`, `13B30`; A2's `CMorphMgr` slot bodies (A2 3.8); stdshader source for the `MORPHING` combo; corpus of flexed models and the materials they use |
| Q10 | `GetTriangles` (`27200`) and `GetPerfStats` details, `DrawModelResults_t::m_Materials` (SR 7.9) | REA; trace which callers use them (the `r_drawmodelstatsoverlay` path is a likely one) |
| Q11 | Bone slots available in A1's constant layout (53?) and root-constant budget | A1 `shaders.h`/`vcs.h` read; sa12test with a 53-bone draw |
| Q12 | Are `LockFlexWeights`/`LockBoneMatrices` results written by the caller after the call returns, or only before the draw? | Trace: addresses and the interval of writes (the shim page-protects the returned block in an audit mode) |
| Q13 | Does server.dll use `IStudioRender` (SR 7.11)? | Trace on a listen server; REA of the held pointer's uses |
| Q14 | A1 compute path for `MorphAccumulate` and its latency | A1 task; until it exists phase 6 ships with the CPU fallback and the GPU path off |

## 8. The three risks that could change the plan

1. **Snapshot completeness and ordering (3.4, 5.3).** The parallel path is correct only if every state the stock draw reads is in `ContextBlock`/`DrawRequest` or in A2's sub-stream scope. One missed state (a modulation, an override latch,
   a matrix mode) draws a model wrong in a way only some scenes show. Mutate-after-return and random-order tests are the defence; Q1 (slots 47-51) is the part we cannot yet name.
2. **Lifetime across threads (2.2).** Jobs and the render thread read `ModelData`, bones, geometry and decal lists after the caller's call returned, while B2 evicts and the engine unloads. The epoch rule is simple but covers
   five owners; a hole is a use-after-free in a worker, found late. Poisoning, generation tags and the unload-while-drawn stress test must exist before phase 4 is accepted.
3. **GPU skin and morph equivalence (3.5, Q9).** The stock shaders the morph path needs, and A1 compute, are not read yet. If the hardware-morph route cannot be reproduced, flexed faces stay on the CPU fallback (in a job), the 2x goal for
   servers full of flexed player faces is at risk, and the plan keeps phase 6 limited to bone re-striping.

## 9. Phase 1 results (recording shim, layouts, census)

Code: `gthruster64/native/sr/` (`gmod/studio_gmod.h`, `gmod/istudiorender_gmod.h`, `mdl_view`, `corpus`, `sr_trace.h`, `sr_proxy.h`, `sr_replay.h`, `sr_intent.h`, `sr_fake.h`, `sr_scene.h`, `srtest.cpp`), built and run by `native/build-sr.cmd` (`obj\srtest.exe`). The same script builds `obj\sr\studiorender.dll`, which exports `G64TestedBuilds` (`native\tested_builds.h`), which lists the game build this computer built and tested against (`dll-regroup.md`, "Build lock").

### 9.1 Layouts proven on real data

The corpus walk reads every `.mdl` under `models/` of the eight mounted packs (`fallbacks`, `garrysmod`, `content_cstrike`, `content_hl2`, `hl2_misc`, `hl2_sound_misc`, `hl2_sound_vo_english`, `hl2_textures`) with its `.vvd` and first of `.dx90.vtx`, `.dx80.vtx`, `.sw.vtx`:

- 6343 `.mdl`, 6256 with geometry, 87 without (animation-only), 0 unreadable, 0 failures. 167 flexed, 167 with eyes, 601 with vvd fixups, 2017 multi-LOD.
- 21,062 meshes, 20,691 strip groups, 20,995 strips, 13,726,961 vertices, 36,673,419 indices. Versions 44 to 48. 0.2 s on 8 threads.
- Strides 0x94 (`mstudiomodel_t`), 0x74 (`mstudiomesh_t`), 0xAC (`mstudioeyeball_t`), 0x40 (`mstudiotexture_t`) and the `.vtx` packed sizes hold on all of them; `.vtx` and `.vvd` checksums equal the `.mdl`'s; the meshes' vertex counts add up to the model's; the fixup runs add up to each LOD's vertex count; every index lies inside its strip group; no compressed vvd.
- `mstudiomesh_t` +0x34 holds the real per-LOD vertex counts (`numLODVertexes`, non-increasing, first equals `numvertices`). The pointer slots (+0x30, model +0x78) hold stale compiler values in the file and are never read.
- `studiohdr2index` (0x190) with `name2` overrides the 64-byte name (alyx.mdl: "Alyx.mdl"). VTX indices sit at odd byte offsets, so they are read as packed `uint16_t`.
- Only one loose `.mdl` exists in the install (`gamemodes/terrortown/content/models/ttt/deerstalker.mdl`); Workshop `.gma` content is not scanned (no GMA reader yet).
- `VertexDesc_t` (240), `IndexDesc_t` (24), `MeshDesc_t` (264) sizes and offsets of the SDK x64 compile are in the phase 1 notes for the downstream proxy: `m_pPosition` 88, `m_pBoneWeight` 96, `m_pBoneMatrixIndex` 104, `m_pNormal` 112, `m_NumBoneWeights` 80, `m_ActualVertexSize` 72, `m_nFirstVertex` 232, index pointer 240, index size 256.

### 9.2 Cvar census of the stock DLL (all `ConVar` constructors in static init)

| name | default | flags | notes |
|---|---|---|---|
| `studio_queue_mode` | 1 | 0 | change callback at 0x1800650C0 |
| `r_hwmorph` | 1 | 0x4000 (cheat) | |
| `r_randomflex` | 0 | 0x4000 (cheat) | |
| `r_glint_procedural` | 0 | 0 | |
| `r_glint_alwaysdraw` | 0 | 0 | |

The string inventory has no other `r_*` or `studio_*` cvar names. The `mat_*_shadowmap` bias cvars the earlier review used belong to the client, not to this DLL.

### 9.3 What the offline tests cover (`srtest.exe`, 121 checks, 0 failures)

- Slot order through the raw vtable of a fake (the destructor is slot 52, GMod-only slots 47-51).
- The model views on a real model and on 11 mutated copies, each refused.
- The corpus walk above.
- A scripted scene (13,344 calls, 60 frames, 14 real models) recorded through the proxy into a trace of 13,360 records, parsed back, truncated, and replayed against a fresh fake: 0 differences, every recorded slot but `GetTriangles` replayed. The same trace replayed against 22 fakes with one mutation each: every mutation is reported on its own slot, and the 20 that cannot change later results on no other slot.
- The intent reducer: synthetic cases (split draws, corner order, strip against list, changed bone matrix, material or index each give another intent), and on `male_01` (8 draws, 4449 triangles) splitting the draws and permuting the palette slots leave the intent, a changed bone matrix does not.
- `fstest` (614 checks) and `conformselftest` still pass after the trace container took a magic parameter.

### 9.4 Not done in phase 1

- The downstream recording proxy (wrapped `IMatRenderContext` and `IMesh` feeding the reducer from a live game) is not written; the reducer is tested on synthetic scenes and on geometry rebuilt from real model files. It needs the `MeshDesc_t` offsets above and a thunk table of 236 context slots and 44 mesh slots.
- The stock trace corpus needs the user to run the game with the shim installed (not done: the game was not launched).
- Q1 (meaning of slots 47-51 and the global at 0x7EE600) and the confirmation of the `Bind` slot were open here and are settled in section 10.1. Q2-Q4 (traces, heavy scans) remain open.

## 10. Phase 2 results (model data build, merged buffers, restriping, hardware data)

Code: `gthruster64/native/sr/`: `vertex_format.h/.cpp` (VertexFormat_t bits, layouts, the SDK's compressed normal and bone weight codecs), `model_data.h`, `model_prepare.cpp` (worker-safe build from the three files), `model_restrip.h/.cpp` (bone palette assignment), `model_pack.h/.cpp` (one vertex and one index buffer per LOD and format), `geometry_api.h` (what the build needs from A2: `GeometryService` = X5, `MaterialSource` = 4.2), `model_finish.h/.cpp` (materials, formats, geometry creation, `studiohwdata_t`, unload), `sr_fake_geometry.h` (fakes of the two services), `modeltest.cpp`. Built and run by `native/build-sr.cmd` (`obj\modeltest.exe`, after `obj\srtest.exe`). No DLL yet.

### 10.1 Q1 and the Bind slot: evidence

Binary: `bin\win64\studiorender.dll`, sha256 `f9fd6eb4...0d58da` (the REA evidence carries it). Facts marked **[re-verified]** were read again after `open_binary` on this DLL in the same batch (the REA session is shared; an earlier agent was answered from another binary); the others come from evidence whose subject hash is this DLL's. Addresses are VAs (image base 0x180000000); object offsets are from the `CStudioRenderContext` pointer.

- **Global `0x1807EE600`** has five references: the static initialiser and the matching teardown (`0x180002D07`, `0x18008FC80`), slot 33 (`0x180061BB9`), slot 47 (`0x180061D4D`, `0x180061D68`). Only slot 47 writes it after start-up, and only slot 33 and slot 47 read it. **[re-verified]** No other function in this DLL reads it. So it is cleared only by calling slot 47 with null.
- **Slot 47** (`0x180061D00`) **[re-verified]**: opens the VProf scope `CStudioRenderContext::GMOD_ModelMaterialOverride`, assigns the argument to the global (`CMaterialReference` assign, `0x1800683F0`), and if the byte at `this+0x268` (the previous override type) is 0 calls slot 33 (vtable `+0x108`) with `(global, 0)`.
- **Slot 33** (`0x180061BB0`) **[re-verified]**: `if (type == 0 && global != null) material = global; type = argument; forced = material;` with `type` at `this+0x268` and `forced` at `this+0x260`. The test uses the type stored *before* this call. While no other override is active the global replaces whatever the engine passes, including null: the engine's "clear" call keeps the global.
- **Slot 48** `(idx, material, flag)` (`0x180061BE0`, SR 2.3): `idx <= 0x1F`: `material[idx]` at `this+0x270+idx*8`, `flag[idx]` byte at `this+0x370+idx`. **Slot 49** clears both arrays.
- **Material pick `0x1800045F0`** (called from the group loop `0x1800121A0` at `0x180012308`; also from `0x1800140B5`, `0x18005C475`) reads them: with the context `ctx = *(this+8)`, `forced = ctx+0x250`, `type = ctx+0x258`, and the argument `i` a **texture index of the .mdl** (the caller loads it as `textureIndex = skinRefRow[mesh.material]` and passes `pMaterialFlags[textureIndex]` as the fifth argument): `if (i < 32 && byIndex[i] != null && type == 0) { forced = byIndex[i]; type = flag[i]; }`. So the by-index overrides are keyed by **texture index** (not by mesh index and not by the skin-ref slot), they apply only while no forced override type is active, and the flag byte replaces the override type for that draw (slot 48's `bool` is therefore type 0 or 1, normal or build-shadows). When the result is null and the type is not 2 or 3 the model's own material `ppMaterials[i]` is used.
- **Bind** is GMod `IMatRenderContext` slot 7: `0x1800045F0` binds with `(*param_2 + 0x38)(param_2, material, proxyData)`, param_2 being the render context `0x1800121A0` was given (SR 4.5: SDK slot 9 minus 2). Observed as the call through offset `+0x38` that ends the material setup in the decompiled `0x1800045F0` (after the `$lightmap` handling).
- `pMaterialFlags[t]` (`0x180063100`, the material loader called from LoadModel): 1 when the material's `$clientShader` names `MouthShader`, else 0. The same function ORs `0x2` (env cubemap), `0x20` (frame buffer texture) and `0x80` (bump or phong) into `studiohdr_t::flags` and, for header flag `0x200`, loads `models/obsolete/obsolete` instead of the model's textures. The sizes of the arrays are `numtextures` (`hdr+0xCC`). `finishModel` reproduces all of it through `MaterialInfo`.
- Not read: the client.dll call sites (A2EDA, BFE32, BFE77): which Lua-facing path sets the global, in which order against the by-index calls. The semantics above are all the replacement has to implement; the trace will give the order.

The implementation consequence for phase 3: one `OverrideState { forced, forcedType, global, byIndex[32], flag[32] }` in `ContextBlock`, the three rules above, and the material pick with the texture index. Nothing else of slots 47-51 needs a layout.

### 10.2 What the build does

`prepareModel(mdl, vvd, vtx, options, &ModelData)` reads only the three files and is worker-safe; `finishModel` runs on the game thread (materials), `packGeometry` runs anywhere.

- **Vertices.** The .vvd's LOD 0 order is the raw array through the fixup table (all fixups, in table order). Every LOD indexes it as `model.vertexIndex/48 + mesh.vertexOffset + origMeshVertId`: on all 6256 models with geometry no LOD's vertex id reaches the mesh's per-LOD count (`numLodVertexes[l]`), i.e. a LOD's vertices are a prefix of the mesh's run, so one array serves every LOD. Stock's compaction by `rootLOD` is not needed. Checked: bounding boxes of LOD 1+ lie within those of the root LOD on all models but two authored LOD models (`planks2_lod1`, `wall1b_lod1`), whose LOD 1 is a different mesh.
- **Restriping.** Stock cuts strips to the 53 constant slots and loads the slots per strip from the .vtx's bone state changes. We discard those and plan again from the vertices' own bones (`model_restrip.cpp`): a model with at most `hardwareBones` bones gets one identity palette (slot = bone; all but 314 of the 6,256 models: one range per group, no map to upload); a larger one gets a first fit by fewest new bones, palettes of at most `hardwareBones` (minimum 9: three vertices of three bones). A palette is a *batch*: its triangles in source order, its own vertex run (a vertex used by two palettes is duplicated), and one range with the largest weight count of its triangles. Palettes are interned per model.
- **Packing.** One vertex buffer and one index buffer per (LOD, format): the vertices of every group of the LOD with that format back to back, 16-bit indices relative to the range's base vertex, vertex part padded to 16 bytes (section 3.3, per-group alignment dropped: base-vertex draws need none). The format of a group is the union over the skin families of its materials' `GetVertexFormat`, completed (position, normal, 2D coordinate, and for skinned models bone indices with two weights) and reduced to what the packer fills. Layout order is the D3D9 stream order; compressed vertices use the SDK's UBYTE4 normal-and-tangent and SHORT2 weight codecs.
- **Flex.** Per group a table of `FlexDelta` (vertex of the group's run, flex controller, delta position, delta normal, wrinkle), sorted by flex. The .mdl stores them as float16 (no model of the corpus carries the converted flag); all 3.36 million deltas decode to values below 512.
- **Hardware data.** `StudioLodData::geometry` (was `meshData`; the engine never reads it, inferred, Q4) points at our `LodGeometry`; `studiohwdata_t::lods` points into the `HardwareModel` that owns it, so `unloadModel(hwdata)` needs nothing else. Materials, flags and switch points are in the stock fields. Geometry release is the service's job (deferred past in-flight frames).
- Left for later phases: eyeball records, decal vertex runs and the hardware-morph decal bone remap (phase 3, with their consumers); the asynchronous Prepare/Finish split (phase 5) is only a different caller of the same functions.

### 10.3 Test output (`obj\modeltest.exe`, all 6256 models with geometry of the eight packs, 8 threads, about 4 s per pass)

```
palette size 53: 6256 models, 4.1 s wall
  20691 groups, 20986 draw ranges (the .vtx has 20995 strips), 12224473 triangles
  vertices 13726961 source -> 13726961 built (1.000x), 16460 geometries, 512.4 MB vertex data, 70.0 MB index data
  314 models with a non-identity palette, 3352 palettes, at most 54 in a model; 0 tristrips, 0 odd weight sums, 0 mesh ids out of file order
  build 0.342 ms per model (single thread), publish 0.098 ms; worst skin error 2.44e-04, worst compressed normal 3.85 deg
  167 flexed models (0 with converted flex data), 3362264 flex deltas; 2 models whose LOD 1 leaves LOD 0's bounds
palette size 12: 6256 models, 3.9 s wall
  20691 groups, 28475 draw ranges (the .vtx has 20995 strips), 12224473 triangles
  vertices 13726961 source -> 13887261 built (1.012x), 16460 geometries, 519.6 MB vertex data, 70.0 MB index data
  544 models with a non-identity palette, 10965 palettes, at most 195 in a model; 0 tristrips, 0 odd weight sums, 0 mesh ids out of file order
all checks hold
```

- **Every model builds** (0 failures with 53 and with 12 slots; 12 forces the restriping on 544 models instead of 314).
- **Merged buffers equal the source meshes**: per group, per LOD, the multiset of triangles read back from the uncompressed buffers (position, normal, tangent, coordinates, compared bitwise) equals the triangles read from the .vtx and .vvd by an independent reader.
- **Skinning**: three random poses per model (random rotations, translations up to 64 units); positions and normals skinned through the buffers' palettes equal the CPU skin of the source vertices; the worst position error is 2.4e-4 units (tolerance 2e-5 times the magnitude plus 64).
- **Compression**: the compressed layout decodes to the uncompressed one with identical positions, coordinates, bone indices and weights within 1e-3, normals within 3.85 degrees (tolerance 4.5).
- `finishModel` on a fake material source (six vertex formats, one of them with wrinkle data and three weights) and a fake geometry service: header, switch points, group table and ranges are consistent; `unloadModel` releases every geometry once.
- The draw count is no higher than stock's: 20,986 ranges against 20,995 strips at 53 slots.

### 10.4 What A2 has to provide (interfaces used, `geometry_api.h`)

`GeometryService::createGeometry(desc, blob&&)` (any thread, returns a handle at once; `desc` holds the vertex layout with element offsets and stride, vertex and index counts and the byte offset of the indices in the blob), `isResident(handle)`, `releaseGeometry(handle)` (epoch-deferred); `MaterialSource::findMaterial(path)` returning the material, `GetVertexFormat`, `IsErrorMaterial`, the `$clientShader` test and the three header-flag facts, all read on the game thread at publish time. This is X5 and 4.2 unchanged; the vertex layout is the D3D9 stream order of `VertexFormat_t`, so A1 builds its input layout from `GeometryDesc::layout`. The draw side (X6: palette copy and per-range map) takes a range's `palette` index and the model's palette table; identity palettes need no map.

## 11. Phase 3 onwards: results of the second round

Code in `gthruster64/native/sr/`: `model_build.h/.cpp` (async handshake), `flex.h/.cpp`, `lod.h/.cpp`, `context_block.h`, `a2_api.h`, `draw_request.h/.cpp`, `sr_fake_a2.h`, `sr_test_pool.h`; tests `asynctest.cpp`, `drawtest.cpp`, extended `modeltest.cpp`. `native/build-sr.cmd` builds and runs `srtest`, `modeltest`, `asynctest`, `drawtest`. Binaries were `open_binary`-ed right before each query; every answer below names the subject it came from (studiorender.dll sha256 `f9fd6eb4...`, engine.dll `f65f5e99...`, client.dll `405619a2...`).

### 11.1 Findings

- **Q4 answered, phase 2's retyping was wrong.** engine.dll `0x180110540` (and through `0x18010B330` the "Static Prop color mesh invalid" check in `0x180110430`) reads `studiohwdata_t` below the LOD level: for each LOD from `m_RootLOD` to `m_NumLODs` it takes `m_pMeshData` (offset 0 of `studioloddata_t`), walks `m_NumStudioMeshes` entries of stride 0x10 (`numGroups`, `groups*`), then the groups at stride 0x48, and **sums `numVertices` at +0x20**. The sum is compared with the vertex count in the static prop's `sp_*.vhv` file; a mismatch removes the prop's lighting. `StudioLodData::meshData` is therefore a real `StudioMeshData*` again, and every group's `numVertices` is the .vtx strip group's own count (`GroupData::sourceVertexCount`), not our re-striped count. `HardwareModel` owns the stock-shaped tree (`stockMeshes`, `stockGroups`; only `numVertices`, `flags`, `numStrips` filled). Not read: the other 10 engine sites that call `GetHardwareData`, and the two client.dll sites (EF8E0, 53AFC0). The poison-fill replay stays the backstop.
- **`0x63100` (material loader).** There is no vmt created for a missing material. When no cd-texture directory yields a real material the loader looks every directory up **again with complaints on** (`FindMaterial(path, "Model textures", 1, "<model name> : ")`, prefix string bytes `20 3A 20`) and keeps the error material from the first loop. `MaterialSource::reportMissing` does this; the test checks one report per texture and directory.
- **`0x60430` (hardware-morph decal bone remap).** Per LOD, bones used by *flexed* vertices get 1-based slots in order of first use (slot 0 reserved); the table has `numBones` ints (-1 for unused) and `m_nDecalBoneCount` is the number of slots. If `slots + 1` exceeds the hardware's bone slots (hwconfig slot 29) stock warns "Hardware morphing of decals will be busted!" and goes on (`ModelData::decalBonesOverflow`). The inner helper `0x18005FFA0` was not read: the counting rule above is inferred from the caller; 167 flexed models produce a remap, none overflows.
- **Q9, stock hardware morph (`0x180013B30` ProcessFlexedMesh_SO, `0x18000C850`, `0x180026140`).** It is a CPU accumulate into a sparse per-vertex table that the morph object uploads. Per flex of the mesh: weights `w` and delayed `wd` of the controller and `pw`, `pwd` of the pair (the flex's own when it has none) go through the flex's ramp (`26140`: identity when target0 = 0 and target1 = 1, else 0 outside (t0, t3), linear up to t1, 1 to t2, linear down); the flex is skipped when all four are within 0.001 of zero. Per vertex animation record: `own = speed/255 * (w - wd) + wd`, `pair = speed/255 * (pw - pwd) + pwd`, `blended = (pair - own) * side/255 + own`, and position and normal deltas (int16 times 1/4096, or the header's scale when flag 0x200000 is set) are added multiplied by `blended`. Meshes of more than 65536 vertices are refused with "Could not process flex ... (> 65536 vertices)". **The converted data is fixed point: stock reads the .mdl's int16 fields after the engine converted them (flag 0x4000); `flex.cpp` reproduces the arithmetic and operation order and takes both encodings.** The GPU accumulate of the design (3.5) is the same sum over `FlexDelta` tables with the weight stage on the CPU; the wrinkle variant (`0x18000CB40`) was not read, its handling in `accumulateFlexes` is inferred.
- **LOD choice (`0x180060790`)**: read and reproduced exactly (`lod.cpp`): metric 100/size, a negative last switch point marks the shadow LOD and is excluded, first LOD whose *next* switch point exceeds the metric.
- **Client call sites of slots 47-51 (client.dll).** `0x1800A2EDA` (in `FUN_1800A2CD0`) is the Lua `GetRenderMesh` path: reads the returned table's `Mesh` (IMesh), `Material` and `Matrix`, warns "GetRenderMesh is given Lua Mesh, but not a Material! No mesh override will happen!", then calls slot 50 (`SetRenderMeshCount(1)`) and slot 51 (`SetRenderMesh(0, mesh, material, matrix)`) and points a draw record at the model matrix. `0x1800BFE32` and `0x1800BFE77` are two sites of one Lua function (`render.MaterialOverrideByIndex`): with 3 stack values it calls slot 48 (`index`, material or null, **flag 0**), otherwise slot 49. The flag is therefore always 0 (type Normal) from Lua; `render.MaterialOverride` (slot 47) was not among the three sites. The IMesh in the render-mesh path is a front object, which confirms T2: that draw stays on the direct path.
- **Triangle order across palettes.** Stock draws strips in the .vtx's order. The first fit of phase 2 reordered triangles across palettes, which breaks alpha-blended meshes. `PaletteOrder::Sequential` (now the default) makes a palette a run of consecutive triangles, like the .vtx's strips. On the corpus at 53 slots it costs nothing (6,535 ranges both ways over the 314 models that need palettes); with only 12 slots (test setting) 22,374 against 15,165. The test compares every group's draw order with the one-palette build's.
- **Flexes are int16 fixed point in the engine's memory.** The corpus .mdl files are float16; B2 must either convert like the engine does (flag 0x4000 set) or hand us the file as is. The build accepts both.

### 11.2 What was built and how it is tested

| Piece | Evidence (all on the corpus of 6,256 models unless noted) |
|---|---|
| Eyeball records (`EyeData`: eyeball record, body part, model, mesh with material type 1), `GroupData::eyeball` | 167 models with eyes, every eyeball has its mesh and its groups name it |
| Decal geometry (`BuildOptions::keepDecalGeometry`: 40-byte `DecalVertex` per .vtx vertex with model bones, group-local triangle list) | sizes, indices and bones checked on all 13.7 M vertices; kept only on request, a model that gets its first decal is built again (0.4 ms) |
| `model_build`: `prepare` (worker), `finish` (budgeted, game thread), `cancel`; files shared through `shared_ptr`; geometry jobs on workers; Pending until every geometry reports resident | `asynctest`: 120 models equal the synchronous build, 200-model spawn scene with delayed workers and residency (worst finish work in a frame 1.5 ms for a 2 ms budget, nothing Ready before its files were read), 60 random cancels leave no geometry and release nothing twice, a truncated .vtx fails with a reason |
| `finishModel` split into `resolveMaterial`, `planGeometry`, `runGeometryJob`, `publishModel` | same data as before (modeltest unchanged) |
| Body table (`BodyTable`: body parts, model spans, skin rows copied out of the .mdl) | the meshes drawn for random body and skin equal a second reading of the .mdl (480 draws) |
| `context_block.h`: slots 33, 47, 48, 49 and the material pick, `StudioContext` publishing immutable `ContextBlock`s into the frame arena | truth table in `drawtest` |
| `a2_api.h` + `draw_request.cpp`: `StudioDrawer::drawModel` (LOD, binds, arena copies, ordered slot, pins), `recordDraw` (only reads the request), batches of 16 into jobs, `RetireList` | inline and parallel (batch 16, 1, 7; delayed workers) execute identical operation logs and the same proxy order; the same when the caller overwrites bones, flex arrays, arguments and the context after each call; 300-frame unload-while-drawn stress: 0 draws of released geometry, 0 retired models left, 0 double releases |

### 11.3 Left (before the third round)

- The 53-slot DLL front (`CreateInterface`, the slot bodies mapping `DrawModelInfo_t` and the engine's calling conventions onto `DrawArgs`), `ComputeLighting*`, ambient and local lights in `ContextBlock`, decal and shadow application (the data is built; the ordered op log of 3.6 is not), eyes (`EyeData` is built, the eye mesh job is not written), debug draws and the direct-path cases of T2, `SetLODSwitchValue`.
- The recorder emits the weight stage (`morphWeights`) for flexed groups. The GPU side is not an A1 compute pass: it is the material system's hardware morph (Q9, 11.5), the same one the stock shaders sample. The CPU fallback's dynamic mesh output is not written.
- Q4: ten engine and two client `GetHardwareData` sites not read. Q2, Q3, Q5-Q8, Q10-Q14 as before. Unchecked: whether stock's material pick keeps a by-index choice for the later meshes of the same draw (pick is applied per mesh here).

### 11.4 Third round: the front, lighting, decals, shadows, eyes, debug draws

Recovered from stock (studiorender.dll, sha256 f9fd6eb4...0d58da, base 0x180000000):

- Slots 37 and 38 (`0x180028020`, `0x180028390`): fullbright (config +0x30) returns white; otherwise the cube is summed as n^2 times the face (x>0 uses face 0 else 1, y: 2/3, z: 4/5) accumulated x, y, z as `n2*c + prev`, then the first four lights only. Per light the pre-pass `0x1800280D0` computes the direction (position minus point for types 1 and 3, minus the direction for type 2), the falloff from the unnormalised delta through the table at `0x1800A8370` indexed by `flags & 7` (0: 1/eps, 1: 1/a0, 2: 1/(d a1 + eps), 3: 1/(d a1 + a0), 4: 1/(d2 a2 + eps), 5: 1/(d2 a2 + a0), 6: 1/((d2 a2 + d a1) + eps), 7: 1/(d2 a2 + (a0 + d a1)); 0 beyond `range`), then normalises with `v * (1 / (sqrt(x2+y2+z2) + 1.1920929e-07))`. Point lights give `max(dot, 0) * falloff` (dot summed y, x, z); directional ones `max(-dot(direction, n), 0) * falloff`; spots test the dot, then the cone cosine against `phiDot`/`thetaDot` and use `ratio` or `pow(ratio, falloff)` in double (CRT `0x18007ABF0`). Contributions are added only when positive, in light order. Slot 38 replaces the lambert dot with `max(amount, 0)` (point, directional) or `amount` under the same `>= 0` test (spot). Dispatch tables: `0x1800ACB50` (built at `0x180001080`) and `0x1800AC340` (`0x180001E84`), masks from `0x1800A8358`. `SetLocalLights` (`0x180028450`) derives `flags` from a0/a1/a2 non-zero.
- Open question 1: the by-index material pick does not persist across the meshes of one draw (`0x1800045F0` only reads `ctx+0x250/0x258`, never stores). The per-mesh pick is right.
- `0x18005FFA0`, the decal bone remap helper: per vertex, for each bone, weight non-zero and map entry negative gives the next index. Zero-weight bones are skipped (fixed in `model_prepare.cpp`).
- `0x18000CB40` and `0x18000C850` (wrinkle and plain flex blend): `blended = ((pair - own) * side) * (1/255) + own`; deltas `raw * scale` first, then times the blend (fixed in `flex.cpp`).
- Slot table of the stock vtable at `0x1800915F8`; the test reads the installed DLL and compares all 53 entries.

Built (`native/sr`): `studio_front.*` (all 53 slots; `DrawModelInfo` to `DrawArgs`, LOD written back, static props, arrays, overrides, decal lists, shadows, config, modulation, perf stats, material lists), `sr_main.cpp` (`CreateInterface("VStudioRender025")`, exported `cvar`), `lighting.*`, `decals.*` (ordered operation log with tickets, lazily applied meshes), `eyes.*`, `debug_draw.*` (bone, hitbox, wireframe lines), `direct_path.h` (T2 seam), `vec_math.h`, `ContextBlock` with ambient cube, local lights and view state, A2 ops `Lighting`, `EyeParams`, `Shadow`, `Dynamic`.

Tests (`fronttest.exe`): stock vtable 53 of 53; 20000 random lighting cases bit-identical to a literal transliteration of the stock sequences (both slots, flags 0..7, 0..5 lights); front called through the vtable by slot index; six draws each after one `AddDecal` give exactly 1+2+3+4+5+5 decal meshes with a limit of five, equal inline and on workers; shadow passes open and close once per draw, equal inline and on workers; the DLL links.

Honest limits of this round (what the fourth round, 11.6, replaced is struck there):

- The A2 and data-cache provider in `sr_main.cpp` fails `Connect` honestly until those DLLs exist; the front is exercised through `attach` with fakes.

### 11.5 Left (before the fourth round)

- `GetTriangles` (slot 43), static prop colour meshes, the flashlight pass, the eye-glint regenerator, the cvars, the caller survey and the debug shapes: see 11.6 for what was done and what is still open.
- The A1 compute pass for the weight stage and the CPU fallback's dynamic mesh output are A1/A2 work.

### 11.6 Fourth round: stock decals, eyes, colour meshes, flashlight, cvars, survey

Tests call the stock DLL itself (`stock_dll.h`: the file is found through the game folder, its SHA-256 is checked, the pure functions are called through a fake `this`) and compare every bit.

Decals (read from `0x180005260`, `0x180007650`, `0x18000AF40`, `0x18000ABA0`, `0x18000BD70`, `0x180005D80`, `0x1800074E0`, `0x18000A9B0`, `0x180005020`, `0x1800079B0`, `0x18000B780`; `0x18005E500` is `R_AddVertexToMesh`, the hardware vertex pack, already covered by `vertex_format.cpp`):

- The decal is not ray traced: it is centred on the ray's start and projected orthographically along the delta. Stock `AddDecal` takes two more floats (the scale of the texture coordinates), now in the slot signature, the proxy and the replay.
- Basis: normal = normalise(-delta); right = normalise(cross(up, normal)), with an odd fallback when that is shorter than 0.001; rows right, normal x right, normal. Decal to bone matrices are `ConcatTransforms` in the compiled SSE order. `VectorNormalize` is `v * (1 / (length + 1.1920929e-07))`.
- Per vertex: facing test (weighted `n . row2 >= 0.1`), planar coordinates `((m1 y + m0 x) + m2 z) + m3` weighted over the bones, depth test only with `noPokeThru`, texture coordinates `0.5 * x / radius / scale + 0.5`. Per triangle: all three vertices must face the decal, one must be in range, the three clip codes must share no bit; models with more than one bone or with flexes draw the whole original triangle, others are clipped (Sutherland-Hodgman, order u low, u high, v low, v high) and emitted as a fan. The new vertex's normal is the normalised position (a stock bug, kept).
- Meshes with `NO_DECAL`, translucent meshes of a two pass model and meshes without vertices receive no decals. Eviction: global `1.5 x maxDecals`, per model `maxDecals`, per mesh 0x800 indices; a draw over 0x7FFF indices is skipped.
- Tests against the stock functions: basis and decal-to-bone matrices (4000 cases, 572 refused by both), facing (40000), planar and depth (40000), clipping (20000): 0 differ. The planar sum order had to be matched to the compiled one (the translation joins the z term first).
- Superseded by 11.7: the `$modelmaterial` substitution is done, decals are built per LOD, the per model and global limits follow stock, and strips are emitted in stock's order (`(a, c, b)` for even triangles).

Eyes (`0x1800250A0`, called per eyeball; the table of the procedural texture at `0x1800A8310`):

- The shift is `sign(coordinate) * shift + coordinate` per axis with the config's `eyeShiftX/Y/Z`; the scale is `1 / irisScale + eyeSize` in double precision, times `boneScale / sqrt(3)` (`0.5773672`) when positive, then reciprocal; the planes are `-scale * axis` with the offset `0.5 - dot(origin, plane)`. When `bEyeMove` is clear the view direction is the eyeball's own forward vector, negated.
- 20000 random eyeballs, bones, targets and configs: 0 differ from the stock function.
- `BeginFrame`'s regenerator (`0x180024B30`) creates the 32x32 render target `_rt_eyeglint` and the procedural texture `proc_eyeglint` (group "Model textures", regenerator `0x180023AA0`, which draws the glint list built by `0x180024610` through `0x180024040`), and loads `vgui/black`. Done in 11.7.

Static prop colour meshes: the engine sums `numVertices` over the groups of every mesh to check the lighting file (`.vhv`) against the model; `model_finish.cpp` keeps the .vtx's counts for that. It then lights the prop per .vtx vertex (engine.dll `10EFE0`): through each group's `m_pGroupIndexToMeshIndex` (the .vtx `origMeshVertId`s plus 4 copies of the last, as stock studiorender `64880`-`648E0` builds it) into the colour mesh the group's `m_ColorMeshID` names. Stock numbers `m_ColorMeshID` with one counter per model over the LODs from the root, their meshes and their groups (`63570`, `648E2`); ours does the same, and a draw hands A2 the colour mesh of each group by that number. A null `m_pGroupIndexToMeshIndex` crashed every map with lit static props (0.2.54).

Flashlight (`0x18000DA50`): per shadow entry whose first field is null (`AddShadow` without a material) it sets the flashlight state on the render context (`+0x428`: state copy, matrix copy, depth texture) and draws the model's own materials through `0x1800082E0`. `AddShadow` copies the 0x98 byte flashlight state and the 0x40 byte matrix (`0x18005FC30`). Done in `recordShadows`; tested by counting that the model's meshes are drawn once more.

Cvars: `studio_queue_mode` (default "1", change callback `0x1800650C0`) and `r_hwmorph` (default "1", FCVAR_CHEAT), registered through the verified x64 `ConVar` of `gamesdk/convar.*` (one copy shared by every DLL we build). `studio_queue_mode` selects the drawer's mode between frames; `r_hwmorph` is registered and inert (one flex path, the GPU's).

Caller survey: `sr/tools/slot_callers.py <module>` finds the global the module stores `VStudioRender025` in and lists every call through a slot of it, with the containing function from the exception table. engine.dll: slot 29 (DrawModel) in `0x180104450` and `0x1801079A4`; slot 30 in `0x180104B80` and `0x1801063E0`; slots 14 and 15 (ambient light queries) in `0x1801DEE78`, `0x1801E0647`, `0x1801E02C0`, `0x1801E4D40`; slots 35 to 38 in `0x18010392D`, `0x180103C6F`, `0x18010372A`, `0x180103DBE`, `0x1801091B9`; slot 39 (AddShadow) in `0x180150CF2`; slots 44 and 45 in `0x1801169B8`, `0x18011EC10`, `0x1801224C8`, `0x1801EC9F0`. client.dll: slot 43 (GetTriangles) only in `0x1800EFA4A` (inside `0xEF8E0`); slots 47 to 51 in `0x1800B6EC0`, `0x1800BFF30`, `0x1802F4152`, `0x1800BFE49`, `0x1801BBEE6`, `0x1800BFE6D`, `0x1800A2EB9`; slot 33 in `0x1800BFD21`, `0x1800BFD67`; slots 22 and 23 in `0x18053AF2C`, slots 13, 20, 21 and 29 in `0x18053B13A`. Calls made through a copied pointer outside a 40 instruction window are not seen.

Still open: see 11.7 (the items listed here in the fourth round, `GetTriangles`, the debug shapes, the eye-glint regenerator and the `$modelmaterial` substitution, are done there).

### 11.7 Fifth round: decals per LOD, `GetTriangles`, debug draws, vertex packing, eye glint

Every item is compared with the stock function where the function can be called from a test (`stock_dll.h`); where it cannot, the shapes are transcribed from the disassembly and checked by invariants, and the text says so.

Decals as stock applies them (`0x180005260`): a decal is projected on the game thread onto every LOD from the root up to the decal's limit, each (LOD, material) pair has its own mesh, the per model limit counts decals that found geometry on the root LOD, the global limit (1.5 times the per model maximum) and the 0x800 index budget per LOD and material remove the oldest decal on every LOD, and a model that would need 255 meshes takes no decal. Draws take an immutable per-LOD view. Strip triangles use stock's order and winding (even `(a, c, b)`, odd `(a, b, c)`; 14892 strips in 3000 cases, 119681 triangles, 0 differ from the stock walk). The `$modelmaterial` substitution: `FindVar("$modelmaterial")`, then `FindMaterial(name, "Decal textures")`; a material that is not the error material replaces the decal's. It goes through `DecalMaterials` (a2_api.h), fake in `sr_fake_a2.h`; tested by the materials the draw binds.

`GetTriangles` (slot 43, `0x180027200`): the caller's batch, vertex and index vectors are filled with stock's growth rules through tier0's allocator (`UtlMemory_CalcNewAllocationCount`, `0x1800042B0`; the index vector grows one element at a time, so its allocation count follows stock's), mesh-local vertex ids, stock's strip order, and the pose-to-world matrices of the LOD's bones at output +0x20. 402 calls on real models (639 batches, 660699 vertices, 453526 triangles): every field and the vector layouts equal the stock function (`triangletest.cpp`). The geometry is built lazily and cached per hardware model. A model without tangents leaves the tangent zero where stock leaves it uninitialised; unused weight and bone slots are zero where stock leaves them uninitialised.

Debug draws (`0x18000EC00` bones, `0x1800116B0` hitboxes; `0x180013FD0` tests modes 2 and 3 before the client's render meshes): a bone with a parent is a prism of six quads (the perpendicular chosen by stock's sign table, half width 2) drawn position only with `debug/debugmodelbones`; a hitbox is six quads with `debug/debugsolidmodelhulls`, its `$color` chosen by group modulo 8 from the table at `0x1800A80D0`; corners go through stock's `VectorTransform` sum order. The wireframe is the material `debug/debugmrmwireframe` (or the z-buffered variant with config bit 10), not lines. The translucent hull variant has no caller and is not ported. These shapes were transcribed, not executed against stock (stock's functions need a material system and a mesh builder); the tests check the quad counts and extents.

Vertex packing against `R_AddVertexToMesh` (`0x18005E500`): the stock function runs on 314936 vertices of 300 real models and every packed field (position, normal and tangent dword, colour, texture coordinates, compressed weights, the rigid case) equals `packVertex`; 4000000 random vectors through the stock normal and tangent codecs (`0x18000C590`, `0x18000C6E0`) equal ours. Two fixes came out of it: the codec computes the reciprocal of the component sum first and adds the `+192` bias for a normal's y byte in one addition, and bone weights are scaled by one over their sum, a vertex of three or fewer file bones whose sum is off by more than 0.001 refusing its strip group (stock drops the group).

Eye glint (`eye_glint.h`; `eyeglinttest.cpp` calls the stock functions):

- `BeginFrame` creates `_rt_eyeglint` (32x32, BGRA8888, referenced once more), `proc_eyeglint` (group "Model textures", flags `0x300`, regenerator attached) and finds `vgui/black`; `Shutdown` lets go (`0x180027180`). The services are `TextureService` and `TextureFill` in `a2_api.h`; fakes in `sr_fake_a2.h`. Without a `TextureService` the glint is not created.
- The glint list (`0x180024610`): per local light (at most four) one glint on a sphere of two thirds of the eyeball's radius, at the half vector between the light and the camera, when the light is in front of the eye; a second one on the rim, from the light as seen at the eye's centre, when it is well off the forward axis (cosine below `sqrt(1 - 1/4)`). Local light queries are `0x180028AB0` (the distance falloff routines are the ones `lighting.cpp` already ports; a light of an unknown type leaves the vector as the previous query left it). The eye frame (position at record `+0x38`, forward at `+0x44`) is now returned by `computeEyeFrame`, equal to the stock eye record. 20000 random eyes with random lights and cameras (10462 with glints, 30084 glints): 0 differ.
- One glint (`0x180024040`): five samples of `exp(-25 d^2)` around the pixel (centre weight 20/9, corners 4/9), added to the pixel in linear light through the mathlib's two gamma tables, an out-of-range float to int conversion giving the darkest entry as `cvttss2si` does. The regenerator (`0x180023AA0`) clears the image and draws the list; this port implements the BGRA8888 case (the only format `proc_eyeglint` is created with), where stock has a generic writer for about thirty formats. 5000 random eyes (2578 with glints): 0 images differ from the stock regenerator.
- The gamma tables are rebuilt from the texture gamma (default 2.2, `0x180065C10`). Stock builds the first with a vectorised `powf` that is one unit in the last place off for 2 of 256 entries at gamma 2.2 (6 at 1.8); the 1024 integer entries equal. No pixel of the 5000 images changed.
- The eye draw's glint: `StudioDrawer::prepareEyeGlints` runs on the game thread in `drawModel`, once per eyeball before the slot is reserved, because the download and the render target draw touch material system state that only the game thread may. `EyeGlint::prepare` makes stock's decision (`0x180024ED0`): below `eyeGlintPixelWidthLodThreshold` (pixel width of the eye's sphere, `r_glint_alwaysdraw 0`) the black texture; otherwise, with `r_glint_procedural 0` on a `TextureService` whose `drawsGlintTarget()` is true (stock: DX level 90 or more), `_rt_eyeglint` with the quads of the glint list (`buildGlintVertices`, the geometry of `0x1800261C0`: four vertices and six indices per glint, corners in pixels at texcoord 0, centre at 1, colour at 2, clip positions `(2i)/size - 63/64`); else the 32x32 BGRA image of the procedural texture. The result is an `EyeGlintDraw` in the frame arena; `recordEyeParams` hands it to the stream with `SubStream::setGlint` right after each eye's `setEyeParams`, so the render thread downloads or draws in the order of the draws. `r_glint_procedural` and `r_glint_alwaysdraw` are registered (default 0, flags 0). The backend executes the render target part (clear colour, quads with `___glintbuildmaterial` under identity matrices, restore target and viewport); `setGlint` and `drawsGlintTarget` default to doing nothing / false.
- `eyeglinttest` compares with stock: the list, the regenerator image, and the whole of `0x180024ED0` against fakes of the material system (render context, hardware config, both cvars, procedural texture running stock's regenerator, a dynamic mesh): which texture `$glint` gets, the procedural image, and the render target quads, 6000 random eyes with random cvars and DX levels. `fronttest` checks the glint ops in the stream of real draws (inline and parallel agree).
- Decal lists no longer hold a raw model: `HardwareModel::loaded` is released on unload and a list keeps a `weak_ptr` to it, so `AddDecal` on a list whose model was unloaded does nothing. Draws outside BeginFrame/EndFrame are queued at once (`flushUnframedDraws`), not at the next EndFrame.

Left: the build, load and in-game checks of the whole front (nothing here was run in the game).

### 11.5 GPU flex (Q9 answered, built and tested)

Stock's hardware morph is the path used: `IMorph` objects hold the flex vertices, an accumulation pass draws one point per active weight into `_rt_MorphWeight` and one rectangle per run of a target's vertices into the 256 by 256 tile of the morph in `_rt_MorphAccumulator`, and the vertex shader (`vertexlit_and_unlit_generic` vs 3.0, combo `MORPHING`) reads the tile by vertex id from a vertex texture. The material system implements it (`matsys/morph.*`, `morph_renderer.*`) and the shaders ask for it through `IsHWMorphingEnabled()`, taking the vs 3.0 path only when the hardware config says `HasFastVertexTextures()`, which the renderer now does.

Data path (`GeometryDesc`, `sr/context_stream.*`):
- `model_finish.cpp` builds, for each group with flex deltas, one `RangeMorph` per range of the group: the group's `FlexDelta` entries split by the range their vertex lies in (a range reaches from its base vertex to the next range's), with the flex's own scale applied, the vertex number counted from the range's base vertex, the target set to the model's flex record index, `speed` and `side` as stored, and a fixed-point scale of 32000 over the largest absolute delta so the 16-bit encoding is used to its range.
- `ContextStream::morphWeights` keeps the active flexes of the group being drawn (the recorder emits them before the group's ranges); each `drawGeometry` hands them on as a `FlexDraw` and the host picks the morph of the range (base vertex and group must match; any other range is drawn unflexed).
- Both hosts then run the same three calls (`bindRangeMorph`): `BeginMorphAccumulation`, `AccumulateMorph` (one `MorphWeight_t` per target, the targets without an active flex zero, so the pass draws only the active ones), `EndMorphAccumulation`, then `BindMorph` for the draw and `BindMorph(nullptr)` after it. The weights are the weight stage's (current, delayed, pair, pair delayed), so the shader's blend is `accumulateFlexes`' blend.
- Vertex ids: the renderer draws a geometry shared by many ranges with each stream offset by the base vertex, and sets the mesh's vertex id base to the range's base vertex for a flexed draw, so the id is the vertex within the range as in the morph. The stock-interface path makes one mesh per range, whose vertex numbers start at 0.

Test (`matsys/studiotest.cpp`, scene "a range moved by its flex", modes 1 and 2): one target on the four vertices of the second quad, weights 0.8, 0.3, 0.5, 0.1 from two controllers, speed 128, side 64. Through the renderer's services and through the stock interfaces the quad's pixel columns at mid height are 123 to 199; `accumulateFlexes` moves the vertices by -0.2441, which puts the edges at 122.4 and 199.2. Both within 1.5 pixels is the check. With the draw's `BaseVertexLocation` the old way and fast vertex textures off the quad stayed at 154 to 230 (unflexed).

Not covered: decals on flexed models (`hwMorphDecalBoneRemap`), a flexed group whose range has more than 65536 vertices (the morph tile holds 65536), the wrinkle channel (built, not compared), a CPU fallback for materials without a morph combo (their draw is unflexed), and a real flexed .mdl through the renderer (the scene is synthetic; `drawtest` records the weights of the corpus models but nothing draws them).
