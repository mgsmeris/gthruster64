# GMod x64 IMaterial / IMaterialInternal vtable vs the reference headers

Binary: `GarrysMod\bin\win64\materialsystem.dll` (image base 0x180000000).
Reference: `sdk2013\public\materialsystem\imaterial.h` + `sdk2013\materialsystem\imaterialinternal.h`,
compiled with MSVC x64 and `/d1reportSingleClassLayoutIMaterialInternal` (99 slots, 0..98).

## Result

**One GMod-only virtual, at GMod slot 57, appended to the end of `IMaterial`.** Nothing else is
inserted, removed or reordered.

| GMod slots | Reference slots | Mapping |
|---|---|---|
| 0..56 | 0..56 | identical (`IMaterial`, ending with `IsPrecached` at 56) |
| 57 | none | GMod-only `IMaterial` method (see below) |
| 58..99 | 57..98 | GMod = reference + 1 (all of `IMaterialInternal`) |
| 100 | none | `CMaterial::~CMaterial` (scalar deleting dtor; class-only, not in the interface) |

Part boundaries in GMod: `IMaterial` = slots 0..57 (58 entries; the reference has 57, 0..56).
`IMaterialInternal` own methods = slots 58..99 (42 entries, same as the reference's 57..98).

Quick rule for the replacement: for an `IMaterialInternal` method, GMod slot = reference compiled
slot + 1 if the reference slot is >= 57, otherwise unchanged.

### GMod-only slot 57

`virtual void <unnamed>() ;` (no arguments used, returns nothing). Observed bodies:

- `CMaterial` (0x1800E5E0): `mov byte ptr [rcx+8],1 ; ret` sets a GMod-only bool at `this+8`
  (the reference CMaterial has no field there; GMod's `m_iEnumerationID` is at +0xC).
- `CMaterial_QueueFriendly`: forwards to the real-time material (`mov rcx,[rcx+8]; jmp [rax+1C8h]`).
- `CMaterialSubRect` and `CDummyMaterial`: plain `ret`.

What the flag does (observed): `CMaterial::Uncache(bool bPreserveVars)` (GMod slot 62) does
`if (this->byte8 && m_RefCount(+0x2C) > 0) skip freeing the vars` i.e. the flag keeps a referenced
material's vars cached across an `Uncache(false)`. The destructor clears it (`mov byte [r14+8],0`)
before its inlined Uncache. Name unknown (inferred meaning: "mark as persistent / don't uncache
while referenced"). Nothing in shaderapidx9.dll or materialsystem.dll calls it through the
vtable except the QueueFriendly forwarder; the caller is presumably engine/client.
A D3D12 shader API does not need to call it, but any class implementing IMaterial must have it.

## Full slot table (GMod slot -> reference slot -> method)

CMaterial primary vtable RVA 0xADF68 (RTTI `.?AVCMaterial@@`, 101 entries).
"Evidence" codes: **D** = CDummyMaterial body matches reference `mat_stub.cpp` (vtable 0xB6F90, 58 entries);
**B** = CMaterial body matches reference `cmaterial.cpp` (field/flag/strings);
**C** = independent call site; **I** = internal vtable call from another CMaterial method.

| GMod | Ref | Method | Evidence (observed unless marked) |
|---:|---:|---|---|
| 0 | 0 | GetName | D "dummy material" |
| 1 | 1 | GetTextureGroupName | D "dummy group" |
| 2 | 2 | GetPreviewImageProperties | D |
| 3 | 3 | GetPreviewImage | D returns 1 (MATERIAL_PREVIEW_IMAGE_OK) |
| 4 | 4 | GetMappingWidth | D 512 |
| 5 | 5 | GetMappingHeight | D 512 |
| 6 | 6 | GetNumAnimationFrames | D 0 |
| 7 | 7 | InMaterialPage | D false; B false (SubRect true) |
| 8 | 8 | GetMaterialOffset | D (same body as CMaterial) |
| 9 | 9 | GetMaterialScale | D |
| 10 | 10 | GetMaterialPage | D/B NULL (SubRect returns q@+8) |
| 11 | 11 | FindVar | I: FindRepresentativeTexture calls `[rax+58h]` with "$baseTexture" |
| 12 | 12 | IncrementReferenceCount | D ret |
| 13 | 13 | DecrementReferenceCount | D ret |
| 14 | 14 | GetEnumerationID | D 0; B `mov eax,[rcx+0Ch]` (SetEnumerationID at 59 writes +0xC) |
| 15 | 15 | GetLowResColorSample | D ret |
| 16 | 16 | RecomputeStateSnapshots | D ret |
| 17 | 17 | IsTranslucent | D false |
| 18 | 18 | IsAlphaTested | D false |
| 19 | 19 | IsVertexLit | D false; C shaderapidx9 0x12E5B `call [rax+98h]` on m_pMaterial before NeedsFixedFunctionFlashlight (shaderapidx8.cpp:11445) |
| 20 | 20 | GetVertexFormat | D 0; B q@0x58 |
| 21 | 21 | HasProxy | D false |
| 22 | 22 | UsesEnvCubemap | D false |
| 23 | 23 | NeedsTangentSpace | D false |
| 24 | 24 | NeedsPowerOfTwoFrameBufferTexture | D false |
| 25 | 25 | NeedsFullFrameBufferTexture | D false |
| 26 | 26 | NeedsSoftwareSkinning | D false |
| 27 | 27 | AlphaModulate | D ret |
| 28 | 28 | ColorModulate | D ret |
| 29 | 29 | SetMaterialVarFlag | D ret |
| 30 | 30 | GetMaterialVarFlag | D true; B reads m_pShaderParams (+0x38) |
| 31 | 31 | GetReflectivity | D |
| 32 | 32 | GetPropertyFlag | D true |
| 33 | 33 | IsTwoSided | D false |
| 34 | 34 | SetShader | D ret |
| 35 | 35 | GetNumPasses | D 1 |
| 36 | 36 | GetTextureMemoryBytes | D 64 |
| 37 | 37 | Refresh | D ret |
| 38 | 38 | NeedsLightmapBlendAlpha | D false |
| 39 | 39 | NeedsSoftwareLighting | D false |
| 40 | 40 | ShaderParamCount | D 0; B byte @0x32 (m_VarCount); I ReloadTextures calls `[+140h]` |
| 41 | 41 | GetShaderParams | D 0; B q@0x38; I ReloadTextures calls `[+148h]` |
| 42 | 42 | IsErrorMaterial | D false |
| 43 | 43 | SetUseFixedFunctionBakedLighting | D ret |
| 44 | 44 | GetAlphaModulation | D |
| 45 | 45 | GetColorModulation | D |
| 46 | 46 | GetMorphFormat | D 0 |
| 47 | 47 | FindVarFast | D NULL |
| 48 | 48 | SetShaderAndParams | D ret |
| 49 | 49 | GetShaderName | D "Wireframe" |
| 50 | 50 | DeleteIfUnreferenced | D ret |
| 51 | 51 | IsSpriteCard | D false |
| 52 | 52 | CallBindProxy | D ret |
| 53 | 53 | CheckProxyReplacement | D returns this |
| 54 | 54 | RefreshPreservingMaterialVars | D ret |
| 55 | 55 | WasReloadedFromWhitelist | D false; B byte @0x98 (cleared by DecideShouldReloadFromWhitelist, read by ReloadFromWhitelistIfMarked) |
| 56 | 56 | IsPrecached | D true; B `(m_Flags>>1)&1` (MATERIAL_IS_PRECACHED 0x2); I Uncache/Precache call `[+1C0h]` |
| **57** | — | **GMod-only `void ()`** | D ret; B sets byte this+8 = 1; QF forwards |
| 58 | 57 | GetReferenceCount | B dword @0x2C (lock inc/dec'd by ArtificialAddRef/Release) |
| 59 | 58 | SetEnumerationID | B `mov [rcx+0Ch],edx` |
| 60 | 59 | SetNeedsWhiteLightmap | B sets/clears m_Flags bit 0x1 |
| 61 | 60 | GetNeedsWhiteLightmap | B `m_Flags & 1` |
| 62 | 61 | Uncache | B Lock, IsPrecached, clears 0x8/0x2/0x4 flags, "materials/%s.vmt", "GAME" |
| 63 | 62 | Precache | B/I calls IsPrecached `[+1C0h]` then PrecacheVars `[+200h]`(0,0,0,0) |
| 64 | 63 | PrecacheVars | I first calls IsPrecachedVars `[+238h]` |
| 65 | 64 | ReloadTextures | I Precache `[+1F8h]`, ShaderParamCount, GetShaderParams |
| 66 | 65 | SetMinLightmapPageID | B `mov [rcx+10h],edx` |
| 67 | 66 | SetMaxLightmapPageID | B `mov [rcx+14h],edx` |
| 68 | 67 | GetMinLightmapPageID | B d@0x10 |
| 69 | 68 | GetMaxLightmapPageID | B d@0x14 |
| 70 | 69 | GetShader | B q@0x20 |
| 71 | 70 | IsPrecachedVars | B `(m_Flags>>2)&1` (0x4) |
| 72 | 71 | DrawMesh(VertexCompressionType_t) | B uses m_pShader; C shaderapidx9 DrawMesh `call [rax+240h]` |
| 73 | 72 | GetVertexUsage | B q@0x60 |
| 74 | 73 | PerformDebugTrace | B valid-renderstate check, flags var bit 0x1 (MATERIAL_VAR_DEBUG) |
| 75 | 74 | NoDebugOverride | B flags var bit 0x2 |
| 76 | 75 | ToggleSuppression | B |
| 77 | 76 | IsSuppressed | B flags var bit 0x4 (NO_DRAW) |
| 78 | 77 | ToggleDebugTrace | B |
| 79 | 78 | UseFog | B flags var bit 0x4000 (NOFOG) |
| 80 | 79 | AddMaterialVar | B `inc byte [rcx+32h]`, realloc m_pShaderParams |
| 81 | 80 | GetRenderState | B Precache() then `lea rax,[rbx+50h]` |
| 82 | 81 | IsManuallyCreated | B `(m_Flags>>4)&1` (0x10); I DecideShouldReloadFromWhitelist calls `[+290h]` |
| 83 | 82 | NeedsFixedFunctionFlashlight | B flags2 0x1000; C shaderapidx9 0x12E6F `call [rax+298h]` after IsVertexLit |
| 84 | 83 | IsUsingVertexID | B flags2 bit 17; C shaderapidx9 DrawMesh `call [rdx+2A0h]` |
| 85 | 84 | MarkAsPreloaded(bool) | B sets/clears m_Flags 0x40 |
| 86 | 85 | IsPreloaded | B `(m_Flags>>6)&1` |
| 87 | 86 | ArtificialAddRef | B sets 0x80, `lock inc [rcx+2Ch]` |
| 88 | 87 | ArtificialRelease | B clears 0x80, `lock dec [rcx+2Ch]` |
| 89 | 88 | ReportVarChanged | B `inc dword [rcx+0B4h]` |
| 90 | 89 | GetChangeID | B d@0xB4 |
| 91 | 90 | IsTranslucentInternal(float) | B uses xmm1 (alpha) compare |
| 92 | 91 | IsRealTimeVersion | B true (QueueFriendly: false) |
| 93 | 92 | ClearContextData | B |
| 94 | 93 | GetRealTimeVersion | B return this (QueueFriendly: q@+8) |
| 95 | 94 | GetQueueFriendlyVersion | B `lea rax,[rcx+0C0h]` (QueueFriendly: return this) |
| 96 | 95 | PrecacheMappingDimensions | B default 0x00400040 (64x64) to +0x18 |
| 97 | 96 | FindRepresentativeTexture | B "$baseTexture" |
| 98 | 97 | DecideShouldReloadFromWhitelist(IFileList*) | B clears byte @0x98, IsManuallyCreated, IsPrecached |
| 99 | 98 | ReloadFromWhitelistIfMarked | B tests byte @0x98, Uncache(false) `[+1F0h]`, Precache `[+1F8h]` |
| 100 | — | ~CMaterial (deleting dtor) | B class-only; QueueFriendly (no dtor) has exactly 100 entries |

## Cross-checks

- Entry counts (RTTI vtable lister): CMaterial 101, CMaterialSubRect 101, CMaterial_QueueFriendly 100,
  CDummyMaterial 58. Reference: 99 interface slots (+1 virtual dtor for CMaterial/SubRect),
  QueueFriendly has no dtor, CDummyMaterial implements only IMaterial (57). Every count is exactly
  reference + 1, so there is exactly one extra interface slot (observed).
- The extra slot lies in the IMaterial part (CDummyMaterial, an IMaterial-only class, has it) and
  after IsPrecached (slot 56 is still IsPrecached in all four classes) (observed).
- Internal vtable calls inside CMaterial all use the shifted numbers for ref >= 57
  (0x1F0 Uncache=62, 0x1F8 Precache=63, 0x200 PrecacheVars=64, 0x238 IsPrecachedVars=71,
  0x290 IsManuallyCreated=82) and unshifted ones below (0x1C0 IsPrecached=56, 0x58 FindVar=11,
  0x140/0x148 ShaderParamCount/GetShaderParams=40/41) (observed).
- Shader API call sites: IsVertexLit 19, NeedsFixedFunctionFlashlight 83, DrawMesh 72,
  IsUsingVertexID 84 (observed).

## Unresolved

- Name and intended caller of GMod slot 57. Signature inferred as `void Fn()`: the CMaterial body
  ignores every argument register, so it is at least compatible with that; a caller passing
  arguments cannot be ruled out from the bodies alone.
- Meaning of the `this+8` byte is inferred from Uncache (keep vars of referenced materials cached).
