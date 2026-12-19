# GMod x64 shaderapidx9.dll vtable layouts vs the reference headers

Binary: `GarrysMod\bin\win64\shaderapidx9.dll` (image base 0x180000000). All addresses below are RVAs.
Reference slot numbers are the MSVC layout of the sdk2013 headers in `layout.txt`.
Method: full `dumpbin /disasm` of shaderapidx9.dll, materialsystem.dll and stdshader_dx9.dll; every slot body
was matched against the reference implementation (fields, constants, strings, callees). Internal calls of the form
`call [vtbl + N*8]` inside shaderapidx9 and the `g_pShaderAPI` call sites in materialsystem.dll are used as
independent pins.

Labels: **observed** = read directly from code; **inferred** = concluded from surrounding evidence.

---

## 1. IShaderAPI (CShaderAPIDx8 subobject +0x380, vtable 0x7d5c8, 289 entries)

### Result

| GMod slots | Content | Reference |
|---|---|---|
| 0-98 | IShaderDynamicAPI 0-98, unchanged | ref 0-98 |
| **99** | **GMod-only: `void ?(Sampler_t sampler)`** sets sampler U/V/W address to `D3DTADDRESS_BORDER` | none |
| 100-253 | ref 99-252 (ClearBuffers ... ClearBuffersObeyStencilEx), shifted +1 | ref 99-252 |
| **254** | **GMod-only: `void ?(bool bMin, int filter)`**: texture filter override (min or mag) | none |
| **255** | **GMod-only: `void ?(bool, bool, int, int, int)`**: blend override (src, dst, op) | none |
| **256** | **GMod-only: same signature as 255**, second blend override (most likely the alpha one) | none |
| **257** | **GMod-only: `float ?() const`** returns the fog max density set by FogMaxDensity | none |
| 258 | `~CShaderAPIBase` (scalar deleting dtor, via a thunk) | ref 259 |
| 259-265 | CShaderAPIBase: OnDeviceInit, OnDeviceShutdown, AdvancePIXFrame, ReleaseShaderObjects, RestoreShaderObjects, GetD3DTexture, QueueResetRenderState | ref 260-266 |
| 266-288 | IShaderAPIDX8: DrawMesh ... ApplyAlphaToCoverage (23 methods) | ref 267-289 |

- **Where the interface ends:** GMod's IShaderAPI is **258 slots (0-257)**, against 259 in the reference. Class-internal virtuals start at 258 (the dtor). Observed.
- **Missing from GMod (reference slot):** CopyRenderTargetToScratchTexture (253), LockRect (254), UnlockRect (255), TexLodClamp (256), TexLodBias (257), CopyTextureToTexture (258), and IShaderAPIDX8::ApplySRGBReadState (ref 290, last).
- **GMod-only:** slots 99, 254, 255, 256, 257.
- Arithmetic check: 259 + 1 - 6 + 4 = 258 interface slots; + 8 CShaderAPIBase + 23 IShaderAPIDX8 = 289. Matches the RTTI count, and slot 289 holds the next vtable's COL pointer. Observed.

### Evidence

Region 0-98 (observed, slot by slot): 0/1 Set/GetViewports, 2 CurrentTime (float to double), 3 GetLightmapDimensions (g_pShaderUtil jump),
4 GetSceneFogMode (dword +0x3640, which slot 175 SceneFogMode compares), 5 GetSceneFogColor (3 bytes), 6-21 the matrix stack
(MatrixMode writes +0xBAC/+0xBB0), 22-29 Color* (scaled by 255 and packed bytes), 30/31 Set{Vertex,Pixel}ShaderConstant, 33 GetWorldSpaceCameraPosition,
34 GetCurrentNumBones (+0x1480), 36 GetCurrentFogType (+0x1330), 40/41 Set{Vertex,Pixel}ShaderIndex (shader manager +8/+0xC),
42 GetBackBufferDimensions (thunk to the device part), 44 GetLight (index*0x58), 49-53 (g_pShaderUtil +0x70/+0x80/+0x88 in sequence),
54 BindStandardTexture (table +0x3AC0, falls through to vtbl 0x4D8 = slot 155 BindTexture), 61-66 Set/Get{Float,Int,Vector}RenderingParameter
(index < 0x14, arrays +0x3980/+0x3930), 67-74 eight stencil setters, 75 ClearStencilBufferRectangle (D3D device), 76 GetDXLevelDefaults,
82 IsHWMorphingEnabled (byte +0x1C59), 84-87 bool/int constants, 89-92 deformation stack (+0x3928, stride 0x48), 95 SetStandardTextureHandle
(writes the +0x3AC0 table read by 54), 96 GetCurrentColorCorrection (g_pShaderUtil), 97 SetPSNearAndFarZ,
98 SetDepthFeatheringPixelShaderConstant (`divss` with +0x1C5C).

Slot 99, GMod-only (body 0x16ef0, observed): takes `int sampler` in edx. For each of D3DSAMP_ADDRESSU/V/W (1, 2, 3) it calls
the D3D wrapper SetSamplerState(sampler, n, 4 = D3DTADDRESS_BORDER), then writes 4 into the shadowed sampler state at
`+0x1600 + sampler*0x28`. stdshader_dx9.dll calls dynamic-API slot 99 at **9 sites** (e.g. 0x18001602D, 0x180024F0D),
each time right after its BindTexture helper with the same sampler number (`edx` = 0 or 5). This is a real
IShaderDynamicAPI-level entry that shaders use. Its name is unknown; something like `SetSamplerBorderAddress(Sampler_t)` fits.

+1 shift from 100 to 253 (observed, with self-consistent internal pins):
- 100 ClearBuffers(bool, bool, bool, int, int); 101 ClearColor3ub and 102 ClearColor4ub (byte packing); 103/105 Bind{Vertex,Pixel}Shader
  (shader manager +0x80/+0x88); 104/106 empty (BindGeometryShader, SetRasterState); 108 ChangeVideoMode (struct copy);
  109 TakeSnapshot (shadow manager +0x3080).
- 113 CopyRenderTargetToTexture tail-calls vtbl **0x628 = slot 197** CopyRenderTargetToTextureEx (ref 196).
- 122 ComputeVertexFormat jumps to vtbl **0x3D8 = slot 123** ComputeVertexUsage (ref 122).
- 132 CullMode (string "CullMode: invalid cullMode"; ref 131).
- 156 SetRenderTarget jumps to vtbl **0x620 = slot 196** SetRenderTargetEx (ref 195).
- 157 ClearBuffersObeyStencil jumps to vtbl **0x7E8 = slot 253** ClearBuffersObeyStencilEx (ref 252).
- 189 SetFlashlightState jumps to vtbl **0x690 = slot 210** SetFlashlightStateEx (ref 209).
- Many bodies call vtbl 0x398 = slot 115 FlushBufferedPrimitives (ref 114), and 0x4D8 = slot 155 BindTexture (ref 154).
- 163-168 selection (byte +0x3610), 171-173 FogStart/FogEnd/SetFogZ (+0x1338/+0x133C/+0x1340), 213 GetFogDistances reads the same fields.
- 217/218 Enable/DisableAlphaToCoverage (hw caps bit), 220 SupportsShadowDepthTextures, 221/222 SetDisallowAccess/EnableShaderShaderMutex (globals),
  225 GetShadowDepthTextureFormat, 226 SupportsFetch4 (hw `+0x5C0 & 1`), 227 SetShadowDepthBiasFactors (two floats),
  233 SupportsCSAAMode (vendor 0x10DE), 234 InvalidateDelayedShaderConstants, 238 GetNullTextureFormat, 240 EnableHWMorphing (+0x1C59),
  242 FogMaxDensity (+0x1344), 243 CreateTextures, 246 SupportsNormalMapCompression (hw caps bit 4; GMod has a real implementation, the reference stubs it),
  247/248 empty (EnableBuffer2FramesAhead, PrintfVA), 249 Printf (varargs spill), 250 Knob (returns 0.0f), 251/252 Override{Alpha,Color}WriteEnable,
  253 ClearBuffersObeyStencilEx(bool, bool, bool).
- materialsystem.dll calls `g_pShaderAPI` (global 0x1820F5548) at slots 100-102 and never at 99. This matches ClearBuffers at 100.

GMod-only 254-257 (observed bodies; names inferred):
- 254 (0x16e90): `(bool b, int v)`. If `b`, stores v at +0x3BF0, otherwise at +0x3BF4, flushing (slot 115) on change. The sampler-state
  commit code (0x180020111) uses +0x3F70/+0x3F74 (the same fields from the full object) to override D3DSAMP_MINFILTER (6) and
  D3DSAMP_MAGFILTER (5). This is GMod's `render.PushFilterMin/PushFilterMag` backend.
- 255 (0x19cb0) and 256 (0x19d80): identical prologue `(bool, bool, int, int, int)`. Both map a blend-op enum 0-4 to D3DBLENDOP 1-5,
  convert two blend factors (0x180020DE0), and call into the shadow-state manager (+0x3080): 255 calls 0x18002F2C0, 256 calls 0x18002F4D0.
  This is the `render.OverrideBlend` backend (color and separate-alpha variants; which is which is unresolved).
- 257 (0x17f60): `movss xmm0,[rcx+0x1344]; ret`. This is the getter for the value FogMaxDensity (slot 242) writes.
- materialsystem.dll calls `g_pShaderAPI` vtbl 0x7F0, 0x7F8, 0x800 and 0x808 (slots 254-257), from small forwarders at 0x18002F568..,
  0x1800373D0, 0x180037690, 0x180038EF0 and 0x180038F10. The highest `g_pShaderAPI` slot materialsystem ever calls is 257. Observed.

Class part (observed):
- 258: thunk 0x108b4 (`sub rcx,380h; jmp 0x108c0`). Calls the destructor body, `test bl,1`, then `operator delete(this, 0x3F78)`. This is the scalar deleting destructor.
- 259 OnDeviceInit, 260 OnDeviceShutdown (checks the D3D device), 261 AdvancePIXFrame (empty), 262/263 Release/RestoreShaderObjects,
  264 GetD3DTexture(handle), 265 QueueResetRenderState (`mov byte [+0x3BE9],1`; slot 161 BeginFrame tests +0x3BE9).
- 266 DrawMesh (stores +0x2D00 = m_pRenderMesh), 267 DrawWithVertexAndIndexBuffers, 268 ModifyVertexData (empty), 269 GetBufferedState
  (copies matrices), 270 GetCullMode (material flag 0x2000 = NOCULL), 271 ComputeFillRate, 272 IsInSelectionMode (+0x3610),
  273 RegisterSelectionHit (min/max z clamps into +0x3630/+0x3634), 274 GetBoundMaterial (+0x2D10), 275 ApplyZBias, 276 ApplyTextureEnable(state, stage),
  277 ApplyCullEnable, 278 SetVertexBlendState, 279 ApplyFogMode, 280/281 GetActual{TextureStage,Sampler}Count (hw config),
  282 IsRenderingMesh (+0x2D00 != 0), 283 FogMode (writes +0x1330), 284 GetCurrentFrameCounter, 285 SetupSelectionModeVisualizationState,
  286 UsingSoftwareVertexProcessing (hw caps bit 1), 287 EnabledSRGBWrite (+0x1C58, binds the linear-to-gamma texture on sampler 15),
  288 ApplyAlphaToCoverage (convar test, then jumps to slot 217 or 218).
- ApplySRGBReadState is absent: the vtable ends at 288. Observed.

Unresolved: the real names of 99 and 254-257, and which of 255/256 is the color blend and which the alpha blend.
Their signatures and behaviour are known.

---

## 2. IShaderDevice (CShaderDeviceDx8 vtable 0x7f0e0, 41 entries; CShaderAPIDx8 primary 0x7d478 has the same shape)

- GMod IShaderDevice = **33 slots (0-32)**: reference 0-32 unchanged. **GetDisplayDeviceName (ref 33) is absent.**
- Class part: 33 InitDevice, 34 ShutdownDevice, 35 IsDeactivated, 36 dtor, 37 OtherAppInitializing, 38 EvictManagedResourcesInternal,
  39 OnAdapterSet, 40 ResetRenderState. Total 33 + 6 + 2 = 41. The reference Windows build is 34 + 6 + 2 = 42; DoStartupShaderPreloading
  only exists under DX_TO_GL_ABSTRACTION.

Evidence (observed): 0 ReleaseResources, 1 ReacquireResources (`ReacquireResourcesInternal(0,0,0)`), 2 GetBackBufferFormat, 3 GetBackBufferDimensions
(+0x48/+0x4C), 4 GetCurrentAdapter (+0x40), 5 IsUsingGraphics (device != NULL), 9 Present, 11 SetHardwareGammaRamp (float args), 12-14 Add/Remove/SetView,
15-21 shader manager forwards (+0x10, +0x20, +0x28, then two stubs for the geometry-shader pair, then +0x38, +0x40), 22-29 mesh manager forwards,
30/31 empty (EnableNonInteractiveMode, RefreshFrontBufferNonInteractive), 32 HandleThreadEvent (7-case jump table).
33 (0x26e10) calls 0x180026310 (CreateD3DDevice), and on success calls 0x180023650 with +0x10 (the hwnd) and returns true; this is InitDevice.
34 ShutdownDevice (releases and nulls the global D3D device), 35 IsDeactivated (three-field test), 36 scalar deleting dtor (resets the vptr to 0x7f0e0),
37 OtherAppInitializing(bool), 38 empty, 39/40 `_purecall` in CShaderDeviceDx8. CShaderAPIDx8's primary vtable has 39 = 0x196f0 and
40 = 0x1bfe0, which is the same target as IShaderAPI slot 177 ResetRenderState.

---

## 3. IShaderDeviceMgr (CShaderDeviceMgrDx8 vtable 0x7f050, 17 entries)

- **Identical to the reference**: 0-14 IAppSystem (5) + IShaderDeviceMgr (10), then 15 dtor and 16 GetVidMemBytes. Observed.
- Evidence: 2 QueryInterface compares with "ShaderDeviceMgr001"; 5 GetAdapterCount (+0x18); 6 GetAdapterInfo (stride 0x2E0); 8-10 mode
  queries via IDirect3D9 (+0x30/+0x38/+0x40, format 0x16); 13/14 Add/RemoveModeChangeCallback (CUtlVector at +0x28/+0x38); 15 dtor
  (vptr 0x7f050, delete size 0x60); 16 clamps a 64-bit vidmem value to INT_MAX.

---

## 4. IShaderShadow (CShaderShadowDX8 vtable 0x80c40, 57 entries)

- **Identical to the reference**: 0-51 IShaderShadow (52), then 52 Init, 53 GetShadowState (`lea +0x60`), 54 GetShadowShaderState (`lea +0x270`),
  55 ComputeAggregateShadowState, 56 dtor (vptr 0x80c40). Observed.
- Spot checks: 5-12 are the 8 empty stencil methods; 13/14 color/alpha write masks (+0x68 bits 0-2 and 3); 16 and 43 BlendFunc and
  BlendFuncSeparateAlpha share the helper 0x29160; 18 AlphaFunc (8-case jump table); 30 OverbrightValue (float in xmm2); 33 TexGen empty;
  36 CustomTextureOperation; 44-46 FogMode, SetDiffuseMaterialSource and SetMorphFormat (+0x260/+0x264/+0x290); 49 SetShadowDepthFiltering(sampler);
  50/51 BlendOp and BlendOpSeparateAlpha (enum switches).

---

## 5. IMesh / IVertexBuffer / IIndexBuffer

- CVertexBufferDx8 (0x7b550): 11 = IVertexBuffer (dtor + 10), same as the reference. CIndexBufferDx8 (0x7b5b0): 13 = IIndexBuffer, same as the reference.
- CMeshDX8 (0x7b7f8, 44): 0-26 IMesh primary, same as the reference 27; 27-32 CMeshBase (BeginPass, RenderPass, HasColorMesh, IsUsingMorphData,
  HasFlexMesh, GetMesh); 33-43 CBaseMeshDX8 (SetVertexFormat, SetMorphFormat, GetMorphFormat, SetMaterial, HandleLateCreation, GetPrimitiveType,
  GetVertexBuffer, GetIndexBuffer, NeedsVertexFormatReset, HasEnoughRoom, PreLock). CMeshBase (0x7ad40) has 33 entries, which matches 27 + 6.
- Secondary IIndexBuffer vtable (0x7b960, 13): slot 0 is a `this -= 8` thunk to the dtor, as in the reference.
- Evidence (observed): 1 VertexCount (+0x28 -> +0x18), 2 GetVertexFormat (+0x18), 3 IsDynamic false, 6 GetRoomRemaining 0, 14 SetColorMesh(mesh, offset),
  15 CopyToMeshBuilder ("CopyToMeshBuilder called on something other than a temp mesh."), 22 ModifyBeginEx (bool first), 23 SetFlexMesh(mesh, offset),
  25 MarkAsDrawn empty, 29 HasColorMesh (+0x38 != 0), 31 HasFlexMesh (+0x50), 32 GetMesh (`return this`), 33/34/35 write/write/read +0x18/+0x20/+0x20,
  38 GetPrimitiveType (+0x5C), 39/40 (+0x28/+0x30), 41 NeedsVertexFormatReset (`+0x18 != fmt`), 42 HasEnoughRoom true.

---

## 6. IDebugTextureInfo (CShaderAPIDx8 +0x388, vtable 0x7ded8, 6 entries)

- **Identical to the reference.** Observed: 0 EnableDebugTextureList (byte +9), 1 EnableGetAllTextures (+0xA), 2 GetDebugTextureList (+0x10),
  3 GetTextureMemoryUsed (enum switch), 4 IsDebugTextureListFresh(int), 5 SetDebugTextureRendering (returns the old +0xB).

---

## 7. Hardware config (CHardwareConfig vtable 0x7a8f0, 78): which of reference slots 71-73 is missing

- **CanStretchRectFromTextures (ref 73) is the missing one.** GMod 71 = SupportsBorderColor and 72 = SupportsFetch4.
- Evidence:
  - GMod 72 (0x53a0) returns `caps byte +0x5C0 & 1`. The same bit selects ATI_NO_PCF_FETCH4 in GetShadowFilterMode (0x4aaf), and IShaderAPI
    slot 226 SupportsFetch4 inlines the same read. So bit 0 = m_bSupportsFetch4. Observed.
  - Bit 1 = software vertex processing (IShaderAPI 286) and bit 2 = scissor (IShaderAPI 232 SetScissorRect tests `&4`). Observed.
  - Bit 4 = normal-map compression: hw slot 7 (0x54b0) and IShaderAPI 246 both read `(+0x5C0 >> 4) & 1`. Observed.
    The reference caps have no such field. GMod uses the older ordering: Fetch4, SoftwareVP, Scissor, Float32RT, NormalMapCompression, BorderColor, ...
  - GMod 71 (0x5310) returns bit 5 = the next field after NormalMapCompression = m_bSupportsBorderColor. Inferred from the field order;
    bits 0-4 are pinned by observation.
  - Neither Intel-vendor (0x8086) test in the binary has the CanStretchRect form (DevCaps2 & 0x10 && vendor != Intel). Inferred absence.

---

## Summary of differences that affect a replacement

| Interface | GMod slots | Ref slots | Differences |
|---|---|---|---|
| IShaderAPI (incl. IShaderDynamicAPI) | 258 | 259 | +1 at 99 (sampler border address); ref 253-258 removed; +4 at 254-257 (filter override, 2 blend overrides, fog max density getter) |
| CShaderAPIBase / IShaderAPIDX8 tail | 8 + 23 | 8 + 24 | ApplySRGBReadState missing |
| IShaderDevice | 33 | 34 | GetDisplayDeviceName missing |
| CShaderDeviceBase / Dx8 tail | 8 | 8 | same |
| IShaderDeviceMgr | 15 (+2) | 15 (+2) | same |
| IShaderShadow | 52 (+5) | 52 (+5) | same |
| IMesh / IVertexBuffer / IIndexBuffer | 27 / 11 / 13 | 27 / 11 / 13 | same |
| IDebugTextureInfo | 6 | 6 | same |
| IMaterialSystemHardwareConfig + internal | 78 total | 75 interface | CanStretchRectFromTextures (ref 73) missing; GMod 73-77 as previously found (DLL-name getter + 4 constant counts) |

Note for IShaderDynamicAPI users (stdshader_dx9): every dynamic-API slot from 99 onward is +1 relative to the reference header.

## Interfaces the shader API calls back (materialsystem.dll)

Read from GMod's `CShaderAPIDx8::DrawMesh` (IShaderAPI vtable slot 266, `shaderapidx9.dll` RVA 0x153A0):

| Call | GMod slot | Reference slot (compiled) | Evidence |
|---|---|---|---|
| `IShaderUtil::GetConfig` | 5 (+0x28) | 5 | observed: `call [rax+28h]` on the ShaderUtil global, then `cmp byte [rax+4Bh],0` (m_bSuppressRendering) |
| `IMaterialInternal::DrawMesh(VertexCompressionType_t)` | 72 (+0x240) | 71 | observed: `call [rax+240h]` on m_pMaterial (+0x2D10) with `(fmt >> 10) & 1` |
| `IMaterialInternal::IsUsingVertexID` | 84 (+0x2A0) | 83 | observed: `call [rdx+2A0h]` on m_pMaterial, result passed to SetVertexDecl |
| mesh `GetVertexFormat`, `HasFlexMesh`, `HasColorMesh` | 2, 29, 31 | same | observed in the same function |

Inference: GMod's IMaterial or IMaterialInternal has one method more than the reference before
slot 71. The D3D12 shader API calls these two material methods through their GMod slot
numbers, not through the reference header.

### IShaderUtil (materialsystem.dll, CMaterialSystem subobject +0x10, vtable RVA 0xB0E00)

36 entries, the reference's 36 (IAppSystem 5 + 31). Spot checks, observed: slot 5 GetConfig
returns the config's address (`lea rax,[1800DB080h]`); slot 13 IsInStubMode reads a byte of the
material system; slots 20 and 21 (both OnDrawMesh overloads) first call slot 13 through the
vtable (`call [rax+68h]`); 33 and 35 are `this - 0x10` thunks into CMaterialSystem. The
reference header is used as it is.
