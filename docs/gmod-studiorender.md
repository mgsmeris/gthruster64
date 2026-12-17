# GMod x64 studiorender.dll: reference for a drop-in replacement

Binary: `GarrysMod\bin\win64\studiorender.dll`, 864,592 bytes, sha256 `f9fd6eb4792ca28a48bfca97ce3a30b01e1a2df07fc81d4507bd14f61b0d58da`,
PE32+ x64, image base 0x180000000. All addresses below are RVAs (hex, no prefix) unless written as full VAs.
Sections: .text 1000-8FD6B, .rdata 90000, .data A8000 (virtual size 0x751B6C, file part 0x4200), .pdata 7FA000, _RDATA 7FF000.
Build path string (0xA1458): `...\garrysmod.main\prerelease\src\studiorender\obj\studiorender\win64\Release\studiorender.pdb`.

Method: REA/Ghidra for the PE, a Python PE reader with a disassembler (vtables, RTTI, xrefs), and a throw-away MSVC x64
compile of the sdk2013 headers (`offsetof`/`sizeof` of the SDK structs, for the "SDK" columns).
Reference: `sdk2013/mp/src/public/istudiorender.h`, `studio.h`, `optimize.h`, `appframework/IAppSystem.h`,
`materialsystem/imesh.h`; for the materialsystem side `docs/gmod-materialsystem.md` and `gthruster64/native/sa12/gmod-vtables.md`.

Labels: **observed** = read directly from bytes/code/strings, with an RVA. **inferred** = concluded from surrounding evidence.
Nothing was run in the game; no timing was measured.

Headline results:
- The interface is **`VStudioRender025`**, the same version string as the SDK header (not 026). One interface, one object.
- The vtable has **53 slots**. Slots 0-46 are the SDK order (5 IAppSystem + 42 IStudioRender). Slots 47-51 are five GMod-only
  methods that client.dll calls. Slot 52 is the scalar deleting destructor of the implementing class.
- The code is Valve's stock studiorender with GMod additions: a call-queue (`studio_queue_mode`) in front of every draw, a global
  model material override, 32 per-index material overrides and a "render mesh" override (up to 4 IMesh).
- GMod x64 keeps the **on-disk (32-bit) layout of the .mdl structs**: `mstudiomodel_t` stride 0x94 and `mstudiomesh_t` stride 0x74,
  where an SDK x64 compile gives 0xA0 and 0x78 (section 3.8). The SDK structs shared with callers (DrawModelInfo_t etc.) match the SDK x64 layout.

---

## 1. Exports and served interfaces

### 1.1 Exports (observed, export directory at A6A40 (682560 decimal), DLL name `studiorender.dll`)

| Ordinal | Name | RVA | Kind |
|---|---|---|---|
| 1 | `CreateInterface` | 677D0 | code |
| 2 | `cvar` | 7F88F8 | data, 8 bytes in .data, zero at rest |

No other exports, no forwarders. `cvar` is the tier1 `g_pCVar` pointer: Connect stores the `VEngineCvar004` result there (store at 680DB,
the second store at 680D4 goes to 7F8900, an internal copy). Observed.

### 1.2 CreateInterface (observed, 677D0)

Standard `InterfaceReg` list walk. Head pointer `s_pInterfaceRegs` at 7F88F0, node = `{ fn (+0), name (+8), next (+0x10) }`.
Name compare is 82F50 (case-insensitive string compare). Match: `*pReturnCode = 0`, tail-jump to `fn`. No match: `*pReturnCode = 1`, return 0.
The registration helper is 677B0 (`InterfaceReg::InterfaceReg(fn, name)`); its only caller is the static initialiser at 2CE0.

### 1.3 Served interfaces (observed: one `InterfaceReg` initialiser, 2CE0)

| Name (string RVA) | Node | Factory fn | Returns | Vtable RVA | Slots |
|---|---|---|---|---|---|
| `VStudioRender025` (91550) | 7EE5E8 | 653C0 (`lea rax,[7EDFD0]; ret`) | `&g_StudioRenderContext` = 7EDFD0 | **915F8** | **53** |

- Exactly one name. No `VStudioRender026`, no `VStudioDataCache` (that one is requested, not served).
- The object at 7EDFD0 is a `CStudioRenderContext`, built by a dynamic initialiser at 8FCB0 (stores the vptr at 8FCC6) and by a ctor at 5EF10
  (sets vptr, `[this+8] = 1`, constructs the embedded `StudioRenderContext_t` at `this+0x10` through 5F2E0). `operator delete` size in the
  scalar deleting destructor (5F860) is **0x618**, so the object is 0x618 bytes. Observed.
- RTTI (COL at A0258, hierarchy descriptor at A0280, 8 bases): `CStudioRenderContext`, `CTier3AppSystem<IStudioRender,0>`,
  `CTier2AppSystem<IStudioRender,0>`, `CTier1AppSystem<IStudioRender,0>`, `CTier0AppSystem<IStudioRender>`, `CBaseAppSystem<IStudioRender>`,
  `IStudioRender`, `IAppSystem`. All at offset 0 (single inheritance). So IStudioRender derives from IAppSystem; there is no secondary vtable.
- `[this+8]` is the byte `m_bConnected`-style flag of `CBaseAppSystem`: Connect/Disconnect/Init/Shutdown only run the tier1 cvar and
  tier2/tier3 connect code when it is set (checks at 608BC..., 62EC0, 65083). Inferred name, observed use.
- The renderer proper, `CStudioRender`, is a separate non-virtual object: a pointer variable at A83B8 holding 0x1800AD3E0 (its `.data`
  address, inside the 0x751B6C-byte .data section). Offsets up to 0x740A80 are addressed (`+0x740A80` byte flags in 13FD0), so it is a
  7.5 MB object (decal pool). Every `IStudioRender` method either works on the context (`this+0x10`) or forwards to it. Observed.
  RTTI has no vtable for `CStudioRender` (functor RTTI names `CStudioRender*` member functions only).

---

## 2. IStudioRender vtable (915F8, 53 slots)

Result (observed): slots 0-46 follow the SDK order exactly. The overloaded `SetAmbientLightColors` pair is reversed against the header text
(slot 16 = `const Vector*`, slot 17 = `const Vector4D*`), as MSVC lays out overloads. No SDK slot is missing, none is reordered.
GMod adds slots 47-51 and the destructor at 52. `studiorender.dll` is built from the same `IStudioRender` as `istudiorender.h`, plus these.

Slot numbers = MSVC x64 layout of `istudiorender.h` with `IAppSystem` first (0-4). Byte offset = slot * 8.

### 2.1 IAppSystem part

| Slot | SDK method | RVA | Evidence |
|---|---|---|---|
| 0 | Connect(factory) | 608B0 | requests the interfaces of section 5; returns 0 and prints `StudioRender failed to connect to a required system` unless matsys (7F8928), hwconfig (7F8940) and `VStudioDataCache005` (7EDEC0) are all non-null |
| 1 | Disconnect | 610A0 | zeroes 7EDEC0, then tier2/tier1 disconnect (687C0, 682E0) |
| 2 | QueryInterface(name) | 63900 | calls 67850 (returns the address of CreateInterface, 677D0) and tail-jumps with `(name, NULL)`: same table as CreateInterface |
| 3 | Init | 62E80 | 65760 (tier0/cvar setup), `ConVar_Register` (672E0) when connected, then tail-jumps to `CStudioRender::Init` (5CAC0) if matsys and hwconfig exist, else returns 0 |
| 4 | Shutdown | 65060 | `CStudioRender::Shutdown` (5E190), then `ConVar_Unregister` (673A0) |

### 2.2 IStudioRender part

| Slot | SDK method | RVA | Evidence (observed) |
|---|---|---|---|
| 5 | BeginFrame | 5FEF0 | reads hwconfig slots 8 and 17 into bits 0/1 of the byte at `this+0x48`, bit 2 from cvar `r_hwmorph` (7EE648) cleared when matsys `GetThreadMode()` (slot 11) is non-zero, bit 3 cleared; then tail-jumps to 24B30 (eye glint texture regenerator) |
| 6 | EndFrame | DA40 | `ret` |
| 7 | Mat_Stub(IMaterialSystem*) | 638E0 | `mov [7F8928], rdx` |
| 8 | UpdateConfig | 65390 | copies 0x38 bytes from the argument to `this+0x10` |
| 9 | GetCurrentConfig | 62390 | copies 0x38 bytes from `this+0x10` |
| 10 | LoadModel | 63570 | (hdr, vtx, hwdata). Calls 63100 (materials, strings `Model textures`, `$bumpmap`, `models/obsolete/obsolete`), 64940 (static meshes, strings `R_StudioCreateStaticMeshes (...)`), 60430 (decal bone remap). `Error! Model %s .vtx file out of synch with .mdl` at 635B5 |
| 11 | UnloadModel | 650F0 | walks LODs/groups, `DestroyStaticMesh` through the render context (slot 53, `+0x1A8`) |
| 12 | RefreshStudioHdr | DA40 | `ret` (same stub as slot 6) |
| 13 | SetEyeViewTarget | 64E20 | copies 3 floats from `r9` to `this+0x4C` |
| 14 | GetNumAmbientLightSamples | 62840 | `return 6` |
| 15 | GetAmbientLightDirections | 62380 | returns address A83C0 (6 Vectors) |
| 16 | SetAmbientLightColors(const Vector*) | 64CD0 | 6 x (3 floats + w = 1.0f) into `this+0x88` |
| 17 | SetAmbientLightColors(const Vector4D*) | 64C50 | 0x60 bytes into `this+0x88` |
| 18 | SetLocalLights | 64EA0 | copies up to `min(n, hwconfig slot 24)` LightDesc_t (stride 0x58) to `this+0xE8` via 28450, count to `this+0x248`; then `SetLight(i, desc)` (ctx slot 13) for each, zero descs for the rest up to the hw maximum; if `byte [this+0x35] & 8` or count 0 it calls `DisableAllLocalLights` (ctx `+0x410`) instead |
| 19 | SetViewState | 65000 | origin, right, up, plane normal (4 x 3 floats) to `this+0x58 / 0x64 / 0x70 / 0x7C` |
| 20 | LockFlexWeights | 637E0 | `LockRenderData(n*4)` (ctx slot 183), memset 0, stores the pointer; second pointer for the delayed weights; both are released with `UnlockRenderData` |
| 21 | UnlockFlexWeights | DA40 | `ret` |
| 22 | LockBoneMatrices | 63770 | `LockRenderData(n * 0x30)` (ctx slot 183, `+0x5B8`), then `UnlockRenderData` (184), returns the pointer |
| 23 | UnlockBoneMatrices | DA40 | `ret` |
| 24 | GetNumLODs | 62850 | `return hwdata->m_NumLODs` (`[rdx+4]`) |
| 25 | GetLODSwitchValue | 623C0 | `float [pLODs + lod*0x30 + 8]` |
| 26 | SetLODSwitchValue | 64E40 | stores `[pLODs + lod*0x30 + 8]`; also calls matsys slot 102 (Lock) and 103 (Unlock) around it |
| 27 | SetColorModulation | 64E00 | 3 floats to `this+0x24C` |
| 28 | SetAlphaModulation | 64C40 | float to `this+0x258` |
| 29 | DrawModel | 610F0 | see section 4.1 |
| 30 | DrawModelStaticProp | 617A0 | see section 4.2 |
| 31 | DrawStaticPropDecals | 618C0 | queued or direct to `CStudioRender` 0A260 (via 63920 / 5F130 for the queue copy) |
| 32 | DrawStaticPropShadows | 61AB0 | queued or direct to `CStudioRender` 0DD70 |
| 33 | ForcedMaterialOverride(mat, type) | 61BB0 | GMod-modified: see 2.3 |
| 34 | CreateDecalList | 60AD0 | `jmp 7DC0` with `rcx = [A83B8]` (CStudioRender) |
| 35 | DestroyDecalList | 60AE0 | queued (`CMemberFunctor1<..., StudioDecalHandle_t>` RTTI) or direct |
| 36 | AddDecal | 5F8D0 | queued as `CMemberFunctor14` (ray split into 3 Vectors) or direct |
| 37 | ComputeLighting | 28020 | writes (1,1,1) when `[this+0x30] != 0` (fullbright, `StudioRenderConfig_t::fullbright` at ctx+0x20 = this+0x30) |
| 38 | ComputeLightingConstDirectional | 28390 | same early-out |
| 39 | AddShadow | 5FC30 | string `Cannot call CStudioRenderContext::AddShadows w/ proxies in queued mode!` (91C20); queues a `CMemberFunctor5` |
| 40 | ClearAllShadows | 60340 | queued `CMemberFunctor0` or direct 5BF20 |
| 41 | ComputeModelLod | 60820 | `metric = 100 / unitSphereSize` (0 if size 0), written through `pMetric`; picks the LOD from `m_pLODs[].m_SwitchPoint` |
| 42 | GetPerfStats | 62860 | zeroes `DrawModelResults_t` (`[rdx]`, `[rdx+0x68]`), walks LODs |
| 43 | GetTriangles | 27200 | |
| 44 | GetMaterialList | 623E0 | reads `studiohdr_t::numtextures` (+0xCC) |
| 45 | GetMaterialListFromBodyAndSkin | 62640 | `IMDLCache::GetStudioHdr` (slot 11, `g_pMDLCache` 7F89D0) |
| 46 | DrawModelArray | 61760 | direct tail into `CStudioRender` 5C240 with `ctx = this+0x10`; no queue |

### 2.3 GMod-only slots (observed bodies; names and argument meanings inferred)

| Slot | RVA | Behaviour (observed) | Inferred name | Caller |
|---|---|---|---|---|
| 47 | 61D00 | `(this, IMaterial*)`: logs a VProf scope `GMOD`/`CStudioRenderContext::GMOD_ModelMaterialOverride`, assigns the material to a global `CMaterialReference` at **7EE600**, and if `byte [this+0x268] == 0` calls slot 33 `ForcedMaterialOverride(global, 0)` at once | `SetModelMaterialOverride(IMaterial*)` | client.dll x4 |
| 48 | 61BE0 | `(this, int idx, IMaterial*, bool)`: if `idx <= 0x1F`, `CMaterialReference` at `this+0x270+idx*8` = material (assign 683F0), byte `this+0x370+idx` = bool | `ForcedMaterialOverrideByIndex` | client.dll x5 |
| 49 | 620A0 | clears all 32 references at `this+0x270` and the 32 flag bytes at `this+0x370` | `ResetMaterialOverridesByIndex` | client.dll x1 |
| 50 | 61CE0 | `(this, int n)`: `this+0x390 = clamp(n, 0, 4)` | `SetRenderMeshCount` | client.dll x1 (`edx = 1`) |
| 51 | 61C90 | `(this, int idx (clamped 0..3), r8, r9, [stack] const VMatrix&)`: `this+0x398+idx*8 = r8` (IMesh*), `this+0x3B8+idx*8 = r9` (IMaterial*), 64-byte copy to `this+0x3D8+idx*0x40` (66080) | `SetRenderMesh(idx, IMesh*, IMaterial*, const VMatrix&)` | client.dll x1 (`[r14+8]`, `r15`, matrix on stack at A2F3D) |
| 52 | 5F860 | scalar deleting destructor: sets the vptr, destroys the 32 `CMaterialReference` (683C0), `operator delete(this, 0x618)` when bit 0 of `edx` | `~CStudioRenderContext` | none |

Slot 33 (61BB0), GMod-modified (observed): `if (byte [this+0x268] == 0 && [7EE600] != 0) newMaterial = [7EE600]; [this+0x268] = type; [this+0x260] = newMaterial`.
So while the previous override type is OVERRIDE_NORMAL (0) the global model material replaces whatever the engine asks for.
The array at `this+0x270` is consumed by the material lookup 045F0 (inferred from its calls into 683F0-based references).
Slots 47-51 do not exist in the SDK header. A replacement must expose them at exactly these indices or client.dll calls the wrong function.
Slot 51 with the count of slot 50 drives the render-mesh path in 13FD0 (section 4.3).

---

## 3. Structs shared with callers

All sizes are for GMod x64. "SDK" is the MSVC x64 layout of the sdk2013 headers (compiled, not read by eye).

### 3.1 StudioRenderConfig_t: 0x38, identical to SDK

`fEyeShiftX/Y/Z` 0/4/8, `fEyeSize` 0xC, `fEyeGlintPixelWidthLODThreshold` 0x10, `maxDecalsPerModel` 0x14, `drawEntities` 0x18, `skin` 0x1C,
`fullbright` 0x20, 14 bitfield bits in the dword at 0x24 (`bEyeMove` bit 0 ... `bWireframeDecals` bit 13), `m_nReserved[4]` 0x28.
Observed: UpdateConfig/GetCurrentConfig copy exactly 0x38 bytes (65390, 62390). `drawEntities` 2 and 3 select the bone and hitbox debug renderers
(13FD0 compares `[ctx+0x18]` with 2 and 3, calling 0EC00 and 116B0). `DrawModel` clears `bFlex` (bit 6 of the byte at ctx+0x24) for `STUDIORENDER_DRAW_NO_FLEXES`
and sets `bWireframe` (bit 7) for `STUDIORENDER_DRAW_WIREFRAME` (5BF30), which pins the bit order.

### 3.2 DrawModelInfo_t: 0x1F0, identical to SDK

| Off | Field | Observed use |
|---|---|---|
| 0x00 | m_pStudioHdr | null check at 610F0 |
| 0x08 | m_pHardwareData | `[+4]` NumLODs and `[+8]` pLODs checked non-zero |
| 0x10 | m_Decals | |
| 0x18 / 0x1C / 0x20 | m_Skin / m_Body / m_HitboxSet | 5BF30 passes them to 13FD0 |
| 0x28 | m_pClientEntity | |
| 0x30 | m_Lod | 610F0 clamps it to `[RootLOD, NumLODs-1]`, and writes `-1` handling (see 4.1). `DrawModelStaticProp` (617A0) forces `m_Lod >= hwdata->m_RootLOD` in the caller's struct |
| 0x38 | m_pColorMeshes | dropped (set to 0) when hwconfig slot 41 returns false (13FD0) |
| 0x40 | m_bStaticLighting | |
| 0x44 | m_vecAmbientCube[6] | |
| 0x8C | m_nLocalLightCount | |
| 0x90 | m_LocalLightDescs[4] (LightDesc_t 0x58 each) | |

The queue copy in 610F0 moves 3 x 0x80 + 0x70 = 0x1F0 bytes. Observed.

### 3.3 DrawModelResults_t: 0x78, identical to SDK

0x00 m_ActualTriCount, 0x04 m_TextureMemoryBytes, 0x08 m_NumHardwareBones, 0x0C m_NumBatches, 0x10 m_NumMaterials, 0x14 m_nLODUsed (written at 610F0),
0x18 m_flLODMetric (stored as raw float bits), 0x20 m_RenderTime (`CFastTimer`, an `rdtsc` difference when the `ACCURATETIME` flag 0x10 is set),
0x28 m_Materials (`CUtlVectorFixed<IMaterial*,8>`: 8 pointers) with its count at **0x68**. GetPerfStats zeroes `[+0]` and `[+0x68]` (62888). `DrawModel` zeroes `[+0]` first.

### 3.4 ColorMeshInfo_t: 0x28, identical to SDK

0x00 m_pMesh, 0x08 m_pPooledVBAllocator, 0x10 m_nVertOffsetInBytes, 0x14 m_nNumVerts, 0x18 m_pLightmap, 0x20 m_pLightmapData.
Observed in 12580/11400: `colorMesh = info.m_pColorMeshes + group.m_ColorMeshID * 0x28`; `IMesh::SetColorMesh(colorMesh.m_pMesh, colorMesh.m_nVertOffsetInBytes)`.
Other fields were not read by this DLL's hot path.

### 3.5 studiohwdata_t and its children: identical to SDK x64

| Struct | Size | Fields (observed offsets) |
|---|---|---|
| studiohwdata_t | 0x18 | m_RootLOD 0, m_NumLODs 4, m_pLODs 8, m_NumStudioMeshes 0x10 |
| studioloddata_t | 0x30 | m_pMeshData 0 (read with stride 0x10), m_SwitchPoint 8, numMaterials 0xC, ppMaterials 0x10, pMaterialFlags 0x18, m_pHWMorphDecalBoneRemap 0x20, m_nDecalBoneCount 0x28 |
| studiomeshdata_t | 0x10 | m_NumGroup 0, m_pMeshGroup 8 |
| studiomeshgroup_t | 0x48 | m_pMesh 0, m_NumStrips 8, m_Flags 0xC, m_pStripData 0x10, m_pGroupIndexToMeshIndex 0x18, m_NumVertices 0x20, m_pUniqueTris 0x28, m_pIndices 0x30, m_MeshNeedsRestore 0x38, m_ColorMeshID 0x3A (short), m_pMorph 0x40 |
| StripHeader_t (optimize.h, packed) | 0x1B | numIndices 0, indexOffset 4, numVerts 8, vertOffset 0xC, numBones (short) 0x10, flags (byte) 0x12, numBoneStateChanges 0x13, boneStateChangeOffset 0x17 |

Evidence: `GetLODSwitchValue` 623C0 (`lod*0x30+8`), the group loop 121A0 (stride 0x10 for meshdata, 0x48 for groups, group flags at +0xC,
color mesh id at +0x3A), the strip loop 11400 (stride 0x1B, `numBones` read as a short at +0x10, flags byte at +0x12, state-change count at +0x13,
offset at +0x17; bone state entries are 8 bytes). Mesh group flags: 1 = flexed, 2 = HW skinned, 4 = delta flexed (121A0 tests bits 1 and 2).
A strip with `numBones > 3` prints `Model strip with crazy bone weight count %i` (90DE8) and is skipped (1157B).

### 3.6 Other structs (not copied by value across the DLL boundary)

`model_array_instance_t` 0x30 (one matrix3x4, SDK), `GetTriangles_*` 0x54 / 0x48 / 0x1820 (SDK sizes; GetTriangles 27200 not read in detail),
`LightDesc_t` 0x58 (SDK; stride proven by 64EA0).

### 3.7 StudioRenderContext_t (internal, but the queue copies it; embedded in the object at `this+0x10`, size 0x4C8)

| Ctx off | Object off | Content (observed unless marked) |
|---|---|---|
| 0x00 | 0x10 | `StudioRenderConfig_t` (0x38) |
| 0x38 | 0x48 | flag byte set by BeginFrame: bit 0 hwconfig slot 8, bit 1 hwconfig slot 17, bit 2 HW morphing enabled, bit 3 cleared |
| 0x3C | 0x4C | eye view target (Vector) |
| 0x48 / 0x54 / 0x60 / 0x6C | 0x58 / 0x64 / 0x70 / 0x7C | viewOrigin / viewRight / viewUp / viewPlaneNormal |
| 0x78 | 0x88 | ambient cube, 6 x Vector4D (0x60) |
| 0xD8 | 0xE8 | local lights, 4 x LightDesc_t (0x160) |
| 0x238 | 0x248 | local light count |
| 0x23C / 0x248 | 0x24C / 0x258 | color modulation (3 floats) / alpha modulation |
| 0x250 | 0x260 | forced material override (IMaterial*) |
| 0x258 | 0x268 | forced override type (byte) |
| 0x260 | 0x270 | 32 x `CMaterialReference` (override by index) |
| 0x360 | 0x370 | 32 flag bytes |
| 0x380 | 0x390 | render mesh count (0..4) |
| 0x388 / 0x3A8 / 0x3C8 | 0x398 / 0x3B8 / 0x3D8 | 4 x IMesh*, 4 x IMaterial*, 4 x VMatrix |

The constructor (5F2E0) zeroes 0x4C8 bytes after constructing the 32 references. 5BF30 stores the context pointer at `CStudioRender+8`.

### 3.8 Where GMod differs from the SDK x64 layout: the .mdl structs

| Struct | GMod x64 | SDK x64 compile | Evidence (observed) |
|---|---|---|---|
| mstudiomodel_t | **0x94** | 0xA0 | model lookup at 4570: `imul rax, rax, 0x94` (45D4); bodypart entries are 0x10 bytes (`shl r9,4`) with `base +8`, `nummodels +4`, `modelindex +0xC` |
| mstudiomesh_t | **0x74** | 0x78 | loop step `add rbp, 0x74` (12503 in 121A0) |
| mstudioeyeball_t | 0xAC | 0xAC | `imul rdi, rcx, 0xAC` (13EBE) |
| studiohdr_t, fields up to 0x10C | same | same | numbones 0x9C, numtextures 0xCC, numskinref 0xDC, numskinfamilies 0xE0, skinindex 0xE4, numbodyparts 0xE8, bodypartindex 0xEC, numflexdesc 0x104 |
| studiohdr_t `studiohdr2index` | **0x190** | 0x1A8 | `movsxd rax,[rdx+0x190]` then `[rax+0x14]` (name index) at 5C04C/5C05D (the `Missing LODs for %s` path) |

Conclusion (inferred from these four sites): GMod x64 builds `studio.h` so the structs keep the 32-bit on-disk layout; a replacement that
includes the SDK `studio.h` under x64 must override the pointer-carrying structs (`mstudiomodel_t`, `mstudiomesh_t`, `studiohdr_t` after the first
pointer member) or read them by explicit offsets. Offsets inside `mstudiomesh_t` seen in code: material 0, materialtype 0x18 (1 = eyes), meshid 0x20;
inside `mstudiomodel_t`: nummeshes 0x48, meshindex 0x4C, numeyeballs 0x64, eyeballindex 0x68. These equal the SDK offsets.

### 3.9 Smaller facts

- `IMesh*` in `studiomeshgroup_t.m_pMesh` is a shaderapi `CMeshDX8`; the strip draw calls are plain `IMesh` vtable calls (section 4).
- Vertex formats requested for dynamic meshes: 0x41087, or 0x51087 when the bound material's format has user data (`(fmt>>14)&7 != 0`)
  (12580, F9F0). = POSITION | NORMAL | COLOR | BONE_INDEX | 2 bone weights | TEXCOORD0 2D (+ 4D user data).
- Compressed vertices are refused: `ERROR: model verts have been compressed, cannot render! (use "-no_compressed_vvds")` (90CF0, xref E18F).

---

## 4. Draw path

### 4.1 DrawModel (slot 29, 610F0) down to the mesh draw

Signature seen: `(this, DrawModelResults_t*, const DrawModelInfo_t&, matrix3x4_t* bones, float* flex, float* flexDelayed, const Vector& origin, int flags)`.

1. Null checks on `info.m_pStudioHdr`, `m_pHardwareData`, `m_NumLODs`, `m_pLODs`. Returns early (results zeroed) if any is missing.
2. 62140 (flex/body setup), `IMaterialSystem::GetRenderContext` (matsys slot 98, `+0x310`), `ctx->BeginRender()` (ctx slot 0).
3. LOD selection: `m_Lod == -2` (USESHADOWLOD) uses the last LOD; `-1` computes it from `ctx->ComputePixelWidthOfSphere(origin, 0.5)` (ctx slot 75, `+0x258`)
   and 60790 (metric to LOD); otherwise the value is clamped to `[m_RootLOD, NumLODs-1]`. Result written to `info.m_Lod` and `results->m_nLODUsed`.
4. If flag `STUDIORENDER_DRAW_ACCURATETIME` (0x10): matsys `Lock()` (slot 102) and `Flush(true)` (slot 39) around the timing.
5. `ctx->GetCallQueue()` (ctx slot 145, `+0x488`). **Queued mode**: if the queue pointer is non-null and cvar `studio_queue_mode` (convar at 7EDF88, string `studio_queue_mode` 91538) is non-zero:
   `LockRenderData` (ctx 183) copies of the bone matrices (`numbones * 0x30`), flex weights and delayed weights (`numflexdesc * 4`, `studiohdr_t+0x104`) are made unless the pointer is already render data (`IsRenderData`, ctx 187);
   a 0x6F0-byte `CMemberFunctor5<CStudioRender*, void (CStudioRender::*)(const DrawModelInfo_t&, const StudioRenderContext_t&, matrix3x4_t*, const FlexWeights_t&, int)>` is bump-allocated from the queue arena (limit 0x1000001),
   filled with the 0x1F0-byte info, the context (5F130) and the arguments, and queued by 63920. The arena is released with `UnlockRenderData` (ctx 184) or `ReleaseRenderData` (ctx 186).
   **Direct mode** calls `CStudioRender::DrawModel` (5BF30) immediately with `(g_pStudioRender, info, this+0x10, bones, &flexWeights, flags)`.
6. `ctx->EndRender()` (ctx slot 1) at the end, even on the early out.

`CStudioRender::DrawModel` (5BF30), observed:
- `flags & 0x8000` (STUDIORENDER_GENERATE_STATS) jumps to 59AF0, the stats renderer (same calls plus `debug/modelstats`, 5A7E7).
- Stores ctx at `+8`, bones at `+0xE8`, flex weights at `+0x100/+0x108`.
- GetRenderContext + BeginRender; `MatrixMode(MATERIAL_MODEL = 10)` (ctx slot 18), `PushMatrix` (19), `LoadIdentity` (29); `info.m_pStudioHdr` stored at `+0x110`, LOD `m_pLODs[lod]` at `+0x120`.
- 043F0 (bone setup into the matrix cache at `+0xF0`), then **13FD0** (render dispatch), then, unless flags 0x1200 are set: decals 082E0 (when `ctx+0x380 == 0`, not translucent-only, not flag 0x800), shadows 0DB40 (unless `STUDIORENDER_DRAW_NO_SHADOWS` 0x20), flashlight 0DA50 (when flags & 0x820 == 0).
- `PopMatrix` (ctx 20), `SetNumBoneWeights(0)` (ctx 51), restores the config bits, clears `+8/+0xE8/+0x100/+0x108`, `EndRender`.
- If the LOD has no mesh data: `Msg("Missing LODs for %s, lod index is %d.")` (5C078).

Dispatch 13FD0 (observed):
- `drawEntities == 2` -> bones debug (0EC00); `== 3` -> hitboxes (116B0); otherwise below.
- `ctx.renderMeshCount (ctx+0x380) == 0` (normal model): `hwconfig slot 41` false -> colour meshes dropped; allocates `numbodyparts * 0x10` scratch, calls 04570 for each bodypart (model pick by body), then **13E40** once or twice (twice when the translucent split bit `+0x740A80` is used: opaque then translucent pass).
- 13E40 loops over the selected models: per mesh 250A0 and 25550 (per-eyeball setup, `mstudioeyeball_t` stride 0xAC), 0DE20 (model setup), then **121A0** (draw points).
- `ctx.renderMeshCount > 0`: the render-mesh override path, see 4.3.

121A0 (draw points, `R_StudioDrawPoints` equivalent), observed: for each `mstudiomesh_t` (stride 0x74): material from 045F0 (`$treesway*`, `$translucent_material`, `$basetexture`, `$frame`, `$AlphaTestReference` handling),
then per mesh group (`m_NumGroup`, stride 0x48):
- eyes (`materialtype == 1`): 0FFC0 (eye render, `$eyeorigin`, `$irisu`, `$glint`; builds a dynamic mesh with the CMeshBuilder inline);
- software/dynamic group (`!(flags & MESHGROUP_IS_HWSKINNED)`, or flexed without HW morph, or `iVar == 1`): **0F9F0**;
- otherwise hardware path **12580**.
Finally `SetNumBoneWeights(0)` (ctx 51).

12580 (HW skinned group, `R_StudioDrawStaticMesh` equivalent): with no debug overlay (`+0x24 & 2`, `+0x25 & 3 / 8`) it calls 11400 directly after an optional flex/morph step
(`ctx->BindMorph` slot 92, `+0x2E0`, and 13B30 / 12CA0 for HW morphing). In debug modes (wireframe, normals, tangent frame) it takes a dynamic mesh instead:
`ctx->GetDynamicMeshEx(fmt, 0, 0, material, 0)` (slot 164, `+0x520`), `mesh->SetPrimitiveType(9)`, `LockMesh` (IMesh 18), 210A0 fills it, `UnlockMesh` (IMesh 21), then 115E0.

**11400 (the hardware strip loop, hot)**: observed asm, the same loop as 115E0 without the bone loads:
```
if (hdr->numbones == 1) { ctx->MatrixMode(10); ctx->LoadMatrix(bones[0]); ctx->SetNumBoneWeights(0); }   // slots 18, 21, 51
mesh->SetColorMesh(cm ? cm->m_pMesh : NULL, cm ? cm->m_nVertOffsetInBytes : 0)                        // IMesh slot 14
for each strip (stride 0x1B):
    if (strip.numBones > 3) { Msg("Model strip with crazy bone weight count"); continue; }
    if (numbones > 1) {
        ctx->SetNumBoneWeights(strip.numBones);                                                       // slot 51
        for each BoneStateChange: if (0 <= boneId < 0x100 && hwSlot <= 0x34)
            ctx->LoadBoneMatrix(hwSlot, bones[boneId]);                                                // slot 102 (+0x330), matrix stride 0x30
    }
    mesh->SetPrimitiveType(((strip.flags & 2) | 4) >> 1);                                              // IMesh slot 11 (2 = trilist, 3 = strip)
    mesh->Draw(strip.indexOffset, strip.numIndices);                                                  // IMesh slot 13 (+0x68)
mesh->SetColorMesh(NULL, 0)
```
So **the final draw is `IMesh::Draw(firstIndex, indexCount)` on a static `CMeshDX8` created at LoadModel time**, with bone matrices pushed through
`IMatRenderContext::LoadBoneMatrix` and a matrix stack set up by `MatrixMode/LoadMatrix`. Materials are bound earlier by `IMatRenderContext::Bind` (inside 045F0 and the group loops;
the Bind slot itself was not isolated).

### 4.2 DrawModelStaticProp (slot 30, 617A0) and DrawModelArray (slot 46, 61760)

- Static prop: raises `m_Lod` to the root LOD, GetRenderContext, BeginRender, `GetCallQueue`. If queued (same `studio_queue_mode` test) it builds a functor targeting
  `CStudioRender::DrawModelStaticProp` (5C820) through 5E3B0 / 5F130 with 4 arguments (`info`, ctx copy, `const matrix3x4_t&`, `int flags`); else calls 5C820 directly with `(g_pStudioRender, info, this+0x10, matrix, flags)`.
- 5C820 reuses the same dispatch: 59AF0 for stats, **13FD0**, decals 82E0, shadows DB40, flashlight DA50 (the call list of 5C820 equals that of 5BF30).
- DrawModelArray: `61760` forwards directly to 5C240 on `g_pStudioRender` with no queueing. 5C240 uses 45F0 (materials), CE50/D090 (vertex fixups), `MatrixMode/PushMatrix/LoadIdentity`,
  `SetNumBoneWeights`, then per instance `LoadMatrix` (ctx 21), `LoadBoneMatrix` (102), `IMesh::SetPrimitiveType` (11), `IMesh::Draw` (13), `PopMatrix`. No engine.dll or client.dll call site of slot 46 was found.

### 4.3 Render-mesh override (slots 50 and 51)

In 13FD0, when `ctx+0x380 > 0` (observed): for i in 0..count-1: 045F0 selects a material from `ctx+0x3A8+i*8`, 65670 copies the bone-0 matrix, `ctx->LoadMatrix(ctx+0x3C8+i*0x40)` (slot 21), then `mesh = *(ctx+0x388+i*8)` and
`mesh->Draw(-1)` (IMesh slot 13, `+0x68`, `-1` = whole mesh). The model's own meshes are not drawn. (Inferred: this is the engine side of an entity "render mesh"; the client passes its own IMesh, material and matrix.)

### 4.4 CPU (software) skinning and flex

Observed code paths, all scalar (no packed SSE in these functions; `mulss` only):

| Function | RVA | Role |
|---|---|---|
| R_StudioDrawDynamicMesh equivalent | **F9F0** | taken for non-HW-skinned groups, for flexed groups without HW morph, and for debug draws. Gets a dynamic mesh (`GetDynamicMeshEx`, ctx 164, format 0x41087/0x51087), builds it with an inlined CMeshBuilder (strings `CMeshBuilder::Begin/End was called without...`), then draws it with 11400 (HW bones) or 115E0 (pre-skinned, no bone matrices). Refuses meshes of 0x8000+ vertices with `Trying to software skin a mesh that will crash the game (%i verts)` (90E20) |
| software process (skin + light) | **210A0**, helper 65900 | fills the CMeshBuilder from `mstudiovertex_t` / bone weights / ambient cube / local lights; `R_StudioSoftwareProcessMesh` equivalent |
| flex only (HW skinned, flexed) | 132E0 | |
| `R_StudioFlexVerts` | **25990** (VProf scope `CStudioRender::R_StudioFlexVerts`, `Other_Model_Rendering`) | applies flex rules/delta flexes on the CPU; errors `ERROR: flex verts have not been converted (queued loader refcount bug?)` (91050) when the vvd flex data is unconverted, and `Could not process flex ... > 65536 vertices` (90D70) |
| HW morphing | 13B30 (scope `HW Morphing`, `ProcessFlexedMesh_SO`), 12CA0 (`R_StudioFlexMeshGroup`, uses `GetFlexMesh` ctx 132 `+0x420`), 0C850, 0CB40 | stream-out morph path, enabled by cvar `r_hwmorph` (7EE648) and hwconfig slot 57 |
| debug/normals | 23380 -> 22760 | uses `GetDynamicMesh` (ctx 54) and `GetMaxToRender` (ctx 127, `+0x3F8`) |
| eyes | 0FFC0, 24ED0, 261C0, 24B30 | `r_glint_procedural`, `r_glint_alwaysdraw`, `_rt_eyeglint` regenerator (`CGlintTextureRegenerator`, vtable 9FF30 area) |
| decals | 05260 (`R_StudioAddDecal` equivalent, strings `Unable to apply decals to model (%s), it has more than 255 unique meshes!`), 5E500/5EA10 (`R_AddVertexToMesh`) | |

Hardware path vs CPU: a typical GMod prop or player model (HW skinned, not flexed) never reaches F9F0/210A0. Flexed faces use 132E0 (skinned on the GPU, flexed through a
second dynamic mesh) or the full CPU path. `r_randomflex`, `r_hwmorph`, `studio_queue_mode` are the DLL's own cvars (constructors at 2D70, 2D30, 2DD0).

### 4.5 Matsys / render-context slots used on the draw path (GMod numbering)

IMaterialSystem (matsys at 7F8928): 11 GetThreadMode (`+0x58`), 39 Flush (`+0x138`), 44-46 Add/Remove release and restore funcs, 70 CreateMaterial, 71 FindMaterial (`+0x238`),
79 FindTexture, 81 CreateProceduralTexture, 82/83 Begin/EndRenderTargetAllocation, 87 CreateNamedRenderTargetTextureEx2, **98 GetRenderContext (`+0x310`)**, 102/103 Lock/Unlock, 108 FindProceduralMaterial (`+0x360`, the `__DepthWrite*`/`__ColorDepthWrite*` family), 119 FindMaterialEx, **122 GMod-only `bool (const char*)` (the missing-material list, `+0x3D0`)**.
Names follow `docs/gmod-materialsystem.md` section 4.

IMatRenderContext (GMod numbering = SDK slot - 2; no `IRefCounted` slots, so slot 0 is BeginRender; anchors from `gmod-materialsystem.md` section 5):

| GMod slot | Offset | Name | Seen in |
|---|---|---|---|
| 0 / 1 | 0x00 / 0x08 | BeginRender / EndRender | every entry point |
| 13 | 0x68 | SetLight | SetLocalLights (64EA0) |
| 18 / 19 / 20 | 0x90 / 0x98 / 0xA0 | MatrixMode / PushMatrix / PopMatrix | 5BF30, 11400, 5C240 |
| 21 | 0xA8 | LoadMatrix(matrix3x4_t) | 11400, 13FD0, 5C240 |
| 29 | 0xE8 | LoadIdentity | 5BF30, 12580 |
| 51 | 0x198 | SetNumBoneWeights | 11400, 5BF30 |
| 52 / 53 | 0x1A0 / 0x1A8 | CreateStaticMesh / DestroyStaticMesh | LoadModel (63990), UnloadModel |
| 54 | 0x1B0 | GetDynamicMesh | 23380, FFC0 |
| 81 / 87 | 0x288 / 0x2B8 | SetFlashlightMode / GetFlashlightMode | 0DA50, 0DB40, eyes |
| 92 | 0x2E0 | BindMorph | 12580 |
| 102 | 0x330 | LoadBoneMatrix | 11400, 5C240 |
| 127 | 0x3F8 | GetMaxToRender | 23380 |
| 130 | 0x410 | DisableAllLocalLights | SetLocalLights |
| 132 / 133 | 0x420 / 0x428 | GetFlexMesh / SetFlashlightStateEx | 12CA0 / DA50 |
| 145 | 0x488 | GetCallQueue | 610F0, 617A0, 618C0, 61AB0, 60340 |
| 164 | 0x520 | GetDynamicMeshEx | 12580, F9F0 |
| 166 / 167 / 168 | 0x530 / 0x538 / 0x540 | GetCurrentMaterial / GetCurrentNumBones / GetCurrentProxy | eyes (261C0) |
| 183-187 | 0x5B8-0x5D8 | LockRenderData / UnlockRenderData / AddRef / Release / IsRenderData | queue copies, LockFlexWeights, LockBoneMatrices |

Slots 52/54/81/87/92/127/130/132/133/166-168/183 follow from `SDK - 2` (and `SDK - 4` for the render-data group, matching the `gmod-materialsystem.md` anchors 183-189); 18-21, 29, 51, 102, 145, 164 are pinned by their behaviour here (matrix-stack, bone, queue pattern) and by the same anchors.
`Bind` and `LoadMatrix(VMatrix)` were not isolated in this DLL (material binding happens inside the helper chain of 045F0, not through a slot number seen in the hot loop).

IMesh (shaderapi `CMeshDX8`, gmod-vtables.md section 5): 11 SetPrimitiveType (`+0x58`), 13 Draw(first, count) (`+0x68`), 14 SetColorMesh (`+0x70`), 18 LockMesh (`+0x90`), 21 UnlockMesh (`+0xA8`),
plus IVertexBuffer slots 3 and 5 (`+0x18`, `+0x28`) from the inlined CMeshBuilder destructor (inferred).
IMaterialSystemHardwareConfig (7F8940), GMod slot numbers: 6, 8, 17, 24 (MaxNumLights: limits SetLocalLights), 29, 32, 41 (colour-on-second-stream gate for `m_pColorMeshes`, inferred from the 13FD0 use), 57 (HW morph gate, inferred), 65, 66.
The GMod hardware config has 78 slots (gmod-vtables.md section 7), so SDK header names do not apply past about slot 9; only 24 and 41 are semantically pinned.

---

## 5. Interfaces requested at Connect

Connect (608B0) first calls three guarded helpers with the factory (each only runs when `[this+8] != 0`; each interface is requested only if its global is still null; each helper loops `factory[i](name, NULL)`), then asks directly for the data cache.

| Helper | Interface name | Global (RVA) | Role |
|---|---|---|---|
| tier1 68090 | `VEngineCvar004` | 7F8900 / **7F88F8** (the `cvar` export) | g_pCVar |
| | `VProcessUtils001` | 7F8908 | |
| tier2 68150 | `VFileSystem022` | 7F8918 | |
| | `VMaterialSystem080` | 7F8920 / **7F8928** | g_pMaterialSystem. **Required** |
| | `InputSystemVersion001` | 7F8930 | |
| | `NetworkSystemVersion001` | 7F8938 | |
| | `MaterialSystemHardwareConfig012` | **7F8940** | g_pMaterialSystemHardwareConfig. **Required** |
| | `DebugTextureInfo001` | 7F8948 | |
| | `VBAllocTracker001` | 7F8950 | |
| | `COLORCORRECTION_VERSION_1` | 7F8958 | |
| | `VP4001` | 7F8960 | |
| | `VMDLLIB001` | 7F8968 | |
| | `QueuedLoaderVersion004` | 7F8970 | |
| tier3 685C0 | `VStudioRender025` | 7F8978 / 7F8980 | its own interface (generic tier3 pattern; engine and client hold the same string) |
| | `VGUI_ivgui008`, `VGUI_Input005`, `VGUI_Panel009`, `VGUI_Surface030`, `VGUI_Scheme010`, `VGUI_System010`, `VGUI_Localize005`, `MatSystemSurface008` | 7F8988-7F89C0 | vgui (unused by the draw path) |
| | `VDataCache003`, `MDLCache004` | 7F89C8, 7F89D0 / 7F89D8 | `g_pMDLCache` is used by GetMaterialListFromBodyAndSkin |
| | `VDmeMakeFileUtils001`, `VPhysicsCollision007`, `VSoundEmitter002`, `VTEX_003` | 7F89E8-7F8A00 | |
| direct in 608B0 | `VStudioDataCache005` | **7EDEC0** | `IStudioDataCache` (VerifyHeaders, CacheVertexData). **Required** |

Connect fails (returns 0) unless 7F8928, 7F8940 and 7EDEC0 are all non-null. A replacement must be given a factory that can answer at least those three.
Imports of the DLL are only `tier0.dll` (GetCPUInformation, Msg, Warning, Error, ConMsg, ConDMsg, g_pMemAlloc, CVProfile EnterScope/ExitScope, CThreadFastMutex::Lock, thread interlocks) and
`vstdlib.dll` (RandomInt, RandomFloat, KeyValuesSystem), plus KERNEL32. No `materialsystem.dll` import: everything goes through the interface pointers above.

---

## 6. Who calls it

All of these hold the string `VStudioRender025` (observed with a lea/xref):

| Module | Request site | Role |
|---|---|---|
| launcher.dll | string table at 2B9E8 next to `studiorender.dll` (2B9D0) and `VStudioDataCache005` (2B9B8); xrefs 2C07 (list build) and FA6C (tier3 connect) | loads studiorender.dll and registers it in the app-system group (inferred from the `{module, interface}` string layout: `datacache.dll`/`VDataCache003`/`MDLCache004`/`VStudioDataCache005`, `studiorender.dll`/`VStudioRender025`) |
| engine.dll | tier3 connect 2C583C (globals DBD200/DBD208); factory-list search at 2A7E5F; error `Unable to init studio render system version %s` at 229879 | **main caller** (CModelRender) |
| client.dll | tier3 connect 53ABBC (globals A8DE58/A8DE60) | uses the GMod-only slots |
| server.dll | tier3 connect 829CFC | holds the pointer; no slot call found by the pattern scan |
| GameUI.dll, vgui2.dll, hammer_dll.dll, hlmv.exe | tier3 connect (GameUI 6780C and 5CC6F, vgui2 27CCC) | |

Slot usage counts (observed by scanning for `call [[global]+off]` after the global load; window of 30 instructions, so a few sites with long argument setup may be missed):
- **engine.dll**: 10 (LoadModel), 13, 14, 15, 16 (x7), 18, 19, 20, 21, 22, 23, 27 (x10), 28 (x6), 29 DrawModel (x2), 30 DrawModelStaticProp (x3), 31, 32, 33, 34, 35, 37, 38, 39, 40, 41, 44, 45.
- **client.dll**: 13, 16, 18 (x6), 20, 21, 22, 23, 27, 28, 29, 30, 33 (x2), 43, **47 (x4), 48 (x5), 49, 50, 51**. Only client.dll uses slots 47-51.
- No caller of slot 46 (DrawModelArray) and no caller of slots 5-9, 11, 12 from engine/client was found by the scan (the engine reaches them through its own tier3 wrapper before the global is set, or via paths the pattern misses): treat them as required anyway.

Version string: **`VStudioRender025`**, identical in engine.dll (3EFD50), client.dll (7911F0), server.dll (BA0178), launcher.dll (2B9E8), GameUI.dll, vgui2.dll, hammer_dll.dll, hlmv.exe.

---

## 7. Unknowns

1. (Settled for the DLL side in `docs/studiorender-rewrite.md` 10.1: by-index overrides are keyed by texture index, the flag is the override type, the global is written only by slot 47, Bind is context slot 7.) Names and argument types of slots 47-51 are inferred from bodies and from the client call sites (A2EDA, BFE32, BFE77). The exact `IMesh`/`IMaterial` roles of slot 51 are not verified in the Lua-facing code.
2. Offsets of `mstudiomesh_t` beyond +0x20 and of `studiohdr_t` beyond `studiohdr2index` (0x190) were not mapped. Only the strides 0x94 and 0x74 and `studiohdr2index` were proven. The pointer-bearing members (`vertexdata`, `virtualModel`, `animblockModel`) are 32-bit slots or padding in GMod x64: not confirmed.
3. `IMatRenderContext::Bind` and the material binding order inside 045F0 were not traced. The slot used for binding, and whether per-strip `Bind` happens in 121A0 or 12580, is open.
4. IMaterialSystemHardwareConfig slot names for GMod slots 6, 8, 17, 29, 32, 41, 57, 65, 66 are not resolved (GMod's table has 78 entries; the SDK header has 56).
5. `CStudioRender::Init` (5CAC0), the 7.5 MB `CStudioRender` object layout and the decal pool were not read.
6. Behaviour of 62140 (called first in DrawModel: flex weight setup), 04260/043F0 (bone cache), 250A0/25550 (eyeball setup) was only classified by call lists.
7. Whether the queued `CMemberFunctor*` bodies re-enter `CStudioRenderContext` or only `CStudioRender` (the RTTI names say `CStudioRender*`, so inferred: only `CStudioRender`).
8. `StudioRenderContext_t` field names beyond those in 3.7 (flag byte at ctx+0x38, bits 2 and 3) are unknown.
9. `GetTriangles` (27200) and `GetPerfStats` (62860) details, including whether GMod writes `DrawModelResults_t::m_Materials` as in the SDK.
10. Who, if anyone, calls DrawModelArray, DrawStaticPropDecals, DrawStaticPropShadows in GMod (not found in engine/client by the scan).
11. server.dll: no slot call found; whether server uses IStudioRender at all (only SetEyeViewTarget-like data) is open.
12. The semantic of global 7EE600 beyond "the model material override" (set by slot 47, read by slot 33): who else reads it.
