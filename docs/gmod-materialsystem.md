# GMod x64 materialsystem.dll: reference for a drop-in replacement

Binary: `GarrysMod\bin\win64\materialsystem.dll` (PE32+, image base 0x180000000, 1 121 968 bytes, sha256
2f26f006...e788). All addresses are RVAs unless written as `[x]` (a data cell). Method: PE export table,
RTTI scan (complete object locators and vtables), capstone disassembly of every vtable slot body, string
cross-references, and call-site scans in the other GMod DLLs. Nothing was run.

Labels: **observed** = read from the binary; **inferred** = concluded from observed facts (the reason is given);
**unknown** = listed again in section 10.

Reference headers. "V080" means `sdk2013\mp\src\public\materialsystem\imaterialsystem.h` (interface string
`VMaterialSystem080`), which is the reference for GMod. Beware: `gthruster64\native\sa12\layout.txt` was compiled
from the TF-branch header (`VMaterialSystem081`). That header adds `SuspendTextureStreaming` and
`ResumeTextureStreaming` at slots 65/66 and two texture-compositor-template methods at the end of
IMaterialSystem, so every `layout.txt` IMaterialSystem number from 67 up is **V080 + 2**. All V080 numbers
below are layout numbers with that correction (IMatRenderContext is identical in both headers).

Related, already known: `native\sa12\gmod-material.md` (IMaterial, GMod slot 57), `gmod-vtables.md` (shaderapi,
IShaderUtil, hardware config), `gmod-structs.md` (`MaterialSystem_Config_t` is 0x7C bytes in GMod),
`native\qms.h` and `matcache.h` (CMaterialSystem field offsets).

## 1. Exports

| Export | Ordinal | RVA | Note |
|---|---|---|---|
| `CreateInterface` | 1 | 0x6A950 | walks the InterfaceReg list (head `[0x2107908]`, node: +0 create fn, +8 name, +0x10 next) with a name compare at 0x9DE60; `*pReturnCode` = 0 (IFACE_OK) or 1 (IFACE_FAILED); tail-jumps to the create fn. Observed. |
| `cvar` | 2 | 0x2108A68 | data export, a tier1 `ICvar*` slot. The `VEngineCvar004` create fn returns the neighbouring cell `[0x2108A70]`. Observed. |

Nothing else is exported (the export directory has exactly 2 entries).

## 2. Interfaces served by CreateInterface (8)

Registrations are static initialisers that call the InterfaceReg constructor at 0x6A930 (`rcx` reg, `rdx` create fn,
`r8` name). Observed.

| # | Name | Reg object | Create fn | Returns | Vtable RVA (class) |
|---|---|---|---|---|---|
| 1 | `COLORCORRECTION_VERSION_1` | 0xE5440 | 0xC750 | `[0xDB000]` = 0xDB010 | 0xAD898 `CColorCorrectionSystem`, 29 slots (= SDK `IColorCorrectionSystem` count 29) |
| 2 | `VMaterialSystem080` | 0xE8C18 (0x20E8C18) | 0x25930 | object 0xE5BE0 (global `CMaterialSystem`) | primary 0xB0960 (147 slots), IShaderUtil subobject at +0x10 = 0xB0E00 (36) |
| 3 | `VEngineCvar004` | 0x20E8C70 | 0x1D0C0 | `[0x2108A70]` | none (pointer the engine gave us) |
| 4 | `MaterialSystemHardwareConfig012` | 0x20E8C58 | 0x1D040 | `[0x20EA478]` (g_pHWConfig, filled in Connect from the shader API factory) | CHardwareConfig in shaderapidx9 (vtable 0x7A8F0, 78); materialsystem's own stub is `CDummyHardwareConfig` 0xB6D18 (78) |
| 5 | `VMaterialSystemConfig002` | 0x20E8C30 | 0x1CE30 | 0xDB080 | plain `MaterialSystem_Config_t` (0x7C bytes), no vtable |
| 6 | `VMaterialSystemStub001` | 0x20F5470 | 0x42260 | 0xDB4C8 (static `CDummyMaterialSystem`) | primary 0xB71B0 (148), second base at +8 = 0xB7658 (stub IMatRenderContext, 200) |
| 7 | `ShaderSystem002` | 0x20F5840 | 0x4B660 | 0xDB5A8 (CShaderSystem subobject +8) | 0xB85D8, 7 slots; primary CShaderSystem 0xB8520 (22) |
| 8 | `ShaderDLL004` | 0x21078E8 | 0x6A840 | lazily allocated 0x30-byte singleton | 0xB9910 `CShaderDLL`, 6 slots |

Notes (observed):
- `VMaterialSystem080` is the object itself: the CMaterialSystem constructor (0x15C80) writes vptr 0xB0960 at +0 and
  0xB0E00 at +0x10. `[0xDB050]` = 0xE5BE0 (g_pMaterialSystem), `[0xDB058]` = 0xE5BF0 (g_pShaderUtil),
  `[0xDB598]` = 0xDB5A0 (CShaderSystem), `[0xDB758]` = 0xDB770 (CTextureManager, vtable 0xB8C08, 39),
  `[0xDB4E0]` = 0xDB4F0 (CMorphMgr, vtable 0xB7F80, 17), `[0xDB000]` = color correction.
- `VShaderUtil001` is **not** a CreateInterface name. It is served by the factory callback at 0x23E00 that
  CMaterialSystem hands to the shader API DLL. That factory answers `VFileSystem022` (`[0x2108A88]`),
  `QueuedLoaderVersion004` (`[0x2108AE0]`), `VShaderUtil001` (`[0xDB058]`), and forwards anything else to the
  factory it was given (`[0x20E8AB8]`) or to CreateInterface (0x6A9F0).
- Connect (slot 0, 0x19240) pulls from the shader API factory (`[this+0x2002ED8]`): `ShaderDeviceMgr001` ->
  `[0x20F5550]`, `MaterialSystemHardwareConfig012` -> `[0x20EA478]`, `ShaderApi030` -> `[0x20F5548]`,
  `ShaderDevice001` -> `[0x20F5558]`, `ShaderShadow010` -> `[0x20F5560]`. The error strings are
  `The material system !g_pShaderDeviceMgr!`, `!g_pHWConfig!`, `!g_pShaderAPI!`, `!g_pShaderDevice!`, `!g_pShaderShadow!`.
- Imports are only KERNEL32, tier0 and vstdlib. It loads no other GMod DLL by static import. Shader DLLs are
  loaded at run time by the strings `stdshader_dx%d%s` and `game_shader_generic_garrysmod%s`, then
  `CreateInterface("ShaderDLL004")` is asked of each (stdshader_dx9.dll exports `CreateInterface`, `cvar`, `_ftol3`).
- Also requested by this DLL as a client (strings with code references): `VFileSystem022`,
  `QueuedLoaderVersion004`, `InputSystemVersion001`, `NetworkSystemVersion001`, `VProcessUtils001`,
  `VMDLLIB001`, `DebugTextureInfo001`, `VBAllocTracker001`, `VEngineCvar004`.

All other class vtables found by RTTI (RVA, entries): CMaterial 0xADF68 (101), CMaterial_QueueFriendly 0xADC40 (100),
CMaterialSubRect 0xAF1A0 (101), CDummyMaterial 0xB6F90 (58), CMatQueuedRenderContext 0xB0148 (234),
CMatRenderContextBase 0xB4A38 (234), CMatRenderContext 0xB5190 (236), CTexture 0xB6338 (52),
ITextureInternal 0xB6148 (52), CReferenceToHandleTexture 0xB64E0 (52), CDummyTexture 0xB6AE0 (31),
CMaterialVar 0xB3420 (34), CDummyMaterialVar 0xB6BF0 (33), CMatQueuedMesh 0xB3FC8 (28) + 0xB40B0 (13),
CDummyMesh 0xB7CB8 (28) + 0xB7DA0 (13), IVertexBuffer 0xB3EF8 (11), IIndexBuffer 0xB3F58 (13), CMorph 0xB7F30 (6) + 0xB7F68 (2),
CTextureBitsRegenerator 0xB2BC8 (2), CDummyMorph 0xB7188 (4), procedural textures 0xB8B58/0xB8BA8/0xB8BC0/0xB8BD8/0xB8BF0 (2 each).

## 3. CMaterialSystem object (offsets from 0xE5BE0, observed)

0x08 byte (set in ctor), 0x10 IShaderUtil vptr, 0x398 material dictionary (RB tree; `matcache.h`), 0x3C0 missing-material
tree (inside the dictionary block), 0x3F0 CMatLightmaps, 0x24C8 per-thread render-context cell (thread-local get/set go
through tier0 imports `[0xAD3A8]`/`[0xAD3B8]`), 0x24D0 the hardware `CMatRenderContext`, 0x27E0 two
`CMatQueuedRenderContext` of stride 0x1000368, 0x2002EB4 thread mode, +EB8 ideal mode, +EC0 service thread,
+ED0 shader DLL module, +ED8 shader API factory, +EE0/EE4 adapter/flags, +EE8 material proxy factory, +EF0/F10 release and
restore func vectors, +F30 requested-editor-materials, +F31 can-use-editor-materials, +FE0 forced texture load path id,
+FE8 async file cache, +FF0 render thread id, +FF4 allocating-render-targets, +FF5 in-stub-mode, +FF7 in-frame,
+FF8 forced-single, +FF9 allowed, +FFA owned, +3000 active async job, +3018 deferred count, +3030 a bool written by slot 128.
Private globals: `[0x20F5548]` IShaderAPI, `[0x20F5550]` IShaderDeviceMgr, `[0x20F5558]` IShaderDevice,
`[0x20F5560]` IShaderShadow, `[0x20EA478]` hardware config, `[0x20EA488]` an IMaterial pointer used as the error/"unbind" material (inferred
from its use as the argument of `Bind` in slot 143 and as `GetRealTimeVersion` target in slot 123), `[0x2108A70]` ICvar.

## 4. IMaterialSystem (VMaterialSystem080)

**GMod interface = 129 slots (0..128).** V080 has 130 (0..129). Evidence for the end: the stub `CDummyMaterialSystem`
(IMaterialSystemStub = IMaterialSystem + `SetRealMaterialSystem`) has `SetRealMaterialSystem` (`mov [rcx+0x10],rdx; ret`)
at slot **129** (0xB71B0 + 129*8, body 0x22D10), and its `FindMaterialEx` forwarder (0x41B60, `[rcx+0x10]`) at
slot 119. Observed.

CMaterialSystem's own vtable has 147 slots: 129 interface + 17 `IMaterialSystemInternal` slots (129..145, same order
as the TF-branch `imaterialsysteminternal.h`) + 1 class-only slot (146). The class vtable has no virtual destructor slot.

Summary versus V080 (GMod slot = V080 slot for 0..105; GMod = V080 - 2 for 106..119; the tail differs):
- **Missing in GMod:** `CreateRenderContext` (V080 106), `SetRenderContext` (V080 107). Also no body for
  `SetRenderTargetFrameBufferSizeOverrides`, `GetRenderTargetFrameBufferDimensions`, `GetDisplayDeviceName`,
  `NewTextureCompositor`, `AsyncFindTexture` (V080 122/123/124/127/128): no slot of the tail matches them by body.
  (The binary has no "ompositor" string either, so there is no texture compositor.)
- **Reordered in the tail:** `CreateTextureFromBits` and `CreateNamedTextureFromBitsEx` are adjacent (126, 127).
- **GMod-only (inferred from bodies):** slots 120, 121, 122, 123, 124, 125 and 128, see the table.

| GMod | V080 | Method | Evidence |
|---|---|---|---|
| 0 | 0 | Connect | `The material system no factory!`, `...requires the filesystem to run!`, `Missing shader API` (0x19240) |
| 1 | 1 | Disconnect | releases `[0x20F5550]` and the shader DLL module, zeroes the globals (0x1A930) |
| 2 | 2 | QueryInterface | tries the shader API factory `[this+0x2002ED8]`, then CreateInterface 0x6A9F0 |
| 3 | 3 | Init() | strings `\hammer.exe`, `-forceallmips` (0x1D840) |
| 4 | 4 | Shutdown | positional only (body at 0x23EF0 not followed past its chained unwind entry) |
| 5 | 5 | Init(pShaderAPIDLL, proxyFactory, fsFactory, cvarFactory) | calls slot 6, stores factories at `[0x20E8C88]`/`[0x20E8CD8]` |
| 6 | 6 | SetShaderAPI | `Cannot set the shader API twice!`, `shaderapidx9` |
| 7 | 7 | SetAdapter | stores +0x2002EE0/+EE4 |
| 8, 9 | 8, 9 | ModInit, ModShutdown | forward to CShaderSystem slots 5 and 6 (`[0xDB598]`+0x28/+0x30) |
| 10 | 10 | SetThreadMode | stores +0x2002EB8 (ideal), +EC0 (`qms.h` OffIdeal) |
| 11, 12, 13 | 11-13 | GetThreadMode, IsRenderThreadSafe, ExecuteQueued | returns +EB4; compares with +FF0; ExecuteQueued is an empty `ret` |
| 14 | 14 | GetHardwareConfig | tail-jumps through `[this+0x2002ED8]` |
| 15, 16, 17, 18 | 15-18 | UpdateConfig, OverrideConfig, GetCurrentConfigForVideoCard, GetRecommendedConfigurationInfo | cvar calls via `[0x2108A70]`; 0x7C-byte compare with 0xDB080; 17 returns 0xDB080; 18 brackets a device-mgr call with slots 102 (Lock) and 103 (Unlock) |
| 19-26 | 19-26 | GetDisplayAdapterCount ... SetMode | forwards to IShaderDeviceMgr (`[0x20F5550]` +0x28/+0x30/+0x40/...) and IShaderDevice; 24 AddModeChangeCallBack |
| 27 | 27 | SupportsMSAAMode | shader API +0x698 |
| 28 | 28 | GetVideoCardIdentifier | returns 0x20EA510 |
| 29 | 29 | SpewDriverInfo | `ShaderAPI: %s` |
| 30 | 30 | GetDXLevelDefaults | shader API +0x260 (IShaderAPI slot 76 in `gmod-vtables.md`) |
| 31, 32 | 31, 32 | GetBackBufferDimensions, GetBackBufferFormat | IShaderDevice slots 3 and 2 |
| 33 | 33 | SupportsHDRMode | hardware config +0x220 |
| 34, 35, 36 | 34-36 | AddView, RemoveView, SetView | IShaderDevice slots 12, 13, 14 |
| 37, 38, 39 | 37-39 | BeginFrame, EndFrame, Flush | EndFrame = 0x1ACE0 (matches `qms.h`) |
| 40 | 40 | SwapBuffers | `Swap_Buffers`, `CMaterialSystem::SwapBuffers` |
| 41 | 41 | EvictManagedResources | shader API +0x5A0 |
| 42, 43 | 42, 43 | ReleaseResources, ReacquireResources | `mat_debugalttab: CMaterialSystem::ReleaseResources/ReacquireResources` |
| 44-47 | 44-47 | Add/RemoveReleaseFunc, Add/RemoveRestoreFunc | CUtlVectors at +0x2002EF0 and +0x2002F10 |
| 48 | 48 | ResetTempHWMemory | shader API +0x598, then texture manager +0x108 |
| 49 | 49 | HandleDeviceLost | shader API +0x638 |
| 50-53 | 50-53 | ShaderCount, GetShaders, ShaderFlagCount, ShaderFlagName | CShaderSystem slots 19, 20, 11 (returns 0x1E), 10 (table at 0xDB660) |
| 54 | 54 | GetShaderFallback | string `wireframe`, shader lookup |
| 55, 56 | 55, 56 | Get/SetMaterialProxyFactory | field +0x2002EE8; Set calls slot 65 (UncacheAllMaterials) |
| 57, 58 | 57, 58 | EnableEditorMaterials, SetInStubMode | bytes +F30 and +FF5 |
| 59, 60 | 59, 60 | DebugPrintUsedMaterials, DebugPrintUsedTextures | `%s (shader: %s) refCount: %d.`; texture manager +0x70 |
| 61, 62 | 61, 62 | ToggleSuppressMaterial, ToggleDebugMaterial | call slot 71 (FindMaterial) with `Other textures`; `Unknown material %s` |
| 63, 64 | 63, 64 | UsingFastClipping, StencilBufferBits | hardware config +0xF8/+0xF0, +0x1D0 |
| 65, 66, 67 | V080 65-67 | UncacheAllMaterials, UncacheUnusedMaterials(bool), CacheUsedMaterials | 65 loops with Lock/Unlock (+0x330/+0x338); 67 only partly read |
| 68, 69, 70 | 68-70 | ReloadTextures, ReloadMaterials(const char*), CreateMaterial | 68 texture manager +0x58/+0x60 |
| 71 | 71 | FindMaterial | calls slot 119 FindMaterialEx (+0x3B8) with context 0 |
| 72-77 | 72-77 | IsMaterialLoaded, FirstMaterial, NextMaterial, InvalidMaterial, GetMaterial, GetNumMaterials | 75 returns 0xFFFF; 76 `node = memory + h*24`; 77 word at +0x3B2 |
| 78, 79, 80, 81 | 78-81 | SetAsyncTextureLoadCache, FindTexture, IsTextureLoaded, CreateProceduralTexture | 78 stores +0x2002FE8; 80 texture manager +0xD0 |
| 82, 83 | 82, 83 | BeginRenderTargetAllocation, EndRenderTargetAllocation | 82 calls shader API slot 115 (FlushBufferedPrimitives) and sets +FF4 |
| 84-87 | 84-87 | CreateRenderTargetTexture, CreateNamedRenderTargetTextureEx, ...Texture, ...Ex2 | 86 jumps to slot 85; 87 checks +FF4 and warns |
| 88-92 | 88-92 | Begin/EndLightmapAllocation, AllocateLightmap, AllocateWhiteLightmap, UpdateLightmap | CMatLightmaps at +0x3F0 |
| 93-96 | 93-96 | GetNumSortIDs, GetSortInfo, GetLightmapPageSize, ResetMaterialLightmapPageInfo | +0x3F0 |
| 97 | 97 | ClearBuffers | via the current render context |
| 98 | 98 | GetRenderContext | thread-local cell at +0x24C8, falls back to the hardware context at +0x24D0 |
| 99 | 99 | SupportsShadowDepthTextures | shader API +0x6E0 (slot 220) |
| 100, 101 | 100, 101 | BeginUpdateLightmaps, EndUpdateLightmaps | +0x3F0 |
| 102, 103 | 102, 103 | Lock, Unlock | called as `[+0x330]`/`[+0x338]` around device-mgr and uncache work; 0x1E590/0x24F30 read a float cvar, `xorps xmm7` (timing) |
| 104, 105 | 104, 105 | GetShadowDepthTextureFormat, SupportsFetch4 | shader API +0x708, +0x710 (slots 225, 226) |
| - | 106, 107 | **CreateRenderContext, SetRenderContext: absent** | slot 106 is SupportsCSAAMode (below) |
| 106 | 108 | SupportsCSAAMode | shader API +0x748 (slot 233) |
| 107 | 109 | RemoveModeChangeCallBack | IShaderDeviceMgr slot 14 |
| 108 | 110 | FindProceduralMaterial | positional |
| 109 | 111 | GetNullTextureFormat | shader API +0x770 (slot 238) |
| 110, 111 | 112, 113 | AddTextureAlias, RemoveTextureAlias | texture manager +0xE8/+0xF0 |
| 112 | 114 | AllocateDynamicLightmap | +0x3F0 |
| 113, 114 | 115, 116 | SetExcludedTextures, UpdateExcludedTextures | texture manager +0xF8/+0x100 |
| 115 | 117 | IsInFrame | byte +0x2002FF7 |
| 116 | 118 | CompactMemory | loop over the two queued contexts (stride 0x1000368) |
| 117 | 119 | ReloadFilesInList | positional |
| 118 | 120 | AllowThreading | 0x184F0 (matches `qms.h`) |
| 119 | 121 | FindMaterialEx | 0x1B880 (matches `matcache.h`); stub forwards it at the same slot |
| **120** | none | GMod-only `void ()` (inferred name: "flush if the queue is too large") | calls `[ctx+0x718]` (slot 227 GetCallQueueInternal) then `[ctx+0x720]` (slot 228); if true prints `Render queue too large, flushing! (This is super slow you shouldn't render so much stuff.)`, waits for the async job at +0x3000, then calls ctx slot 195/0x618 sync. The queued context calls it at the start of its slot 0 (BeginRender) |
| **121** | none | GMod-only, forwards to CTextureManager slot 35 (`[0xDB758]`+0x118), no extra args | unknown semantic |
| **122** | none | GMod-only `bool (const char*)` | builds a CUtlSymbol from the name and looks it up in the tree at +0x3C0 (missing-material list); returns found. engine.dll calls slot 122 with a non-null name after a null test at 0x2F7746 area (`call [r8+0x3D0]`) |
| **123** | none | GMod-only `IMaterial* ()` | returns `[0x20EA488]->GetRealTimeVersion()` (IMaterial slot 94) or NULL |
| **124** | none | GMod-only `void (const char*)` | same lookup as 122, inserts the name when absent (the `NoteMissing` pattern) |
| **125** | none | GMod-only `void (bool)` | clears the missing list (call 0x13860 on +0x3C0), then reads a cvar and may act on it |
| 126 | 125 | CreateTextureFromBits | string `frombits`, `Other textures`, flags 0x100/0x400 | calls slot 127 (+0x3F8) |
| 127 | 129 | CreateNamedTextureFromBitsEx | allocates a 0x28-byte CTextureBitsRegenerator (vtable 0xB2BC8) |
| **128** | (126?) | `void (bool)` | stores a byte at +0x2003030. Not the +0x2002FF4 byte that slots 82/87 use, so it is probably not `OverrideRenderTargetAllocation`, but the `void(bool)` signature is the same. Unresolved |

IMaterialSystemInternal slots (observed bodies, names inferred from the TF-branch header order, which matches in count and kind):
129 GetCurrentMaterial (context slot 166 -> 204), 130 GetLightmapPage, 131/132 GetLightmapWidth/Height (+0x3F0),
133 GetLocalCubemap, 134 ForceDepthFuncEquals(bool), 135 GetHeightClipMode, 136 AddMaterialToMaterialList,
137 RemoveMaterial, 138 RemoveMaterialSubRect (dictionary at +0x398), 139 InFlashlightMode, 140 CanUseEditorMaterials
(byte +F31), 141 GetForcedTextureLoadPathID (+FE0), 142 GetRenderCallQueue (context slot 227 via +0x718), 143 UnbindMaterial,
144 GetRenderThreadId (+FF0), 145 DetermineProxyReplacements (returns 0, `xor eax,eax`), 146 class-only (0x1C650, walks the
dictionary with a bool argument).

## 5. IMatRenderContext

The render context object is `CMatRenderContext` (0xB5190, 236 slots; hardware path, one instance at CMaterialSystem+0x24D0)
or `CMatQueuedRenderContext` (0xB0148, 234; two instances at +0x27E0). Both derive from `CMatRenderContextBase`
(0xB4A38, 234). The stub context at 0xB7658 has 200 slots.

**GMod IMatRenderContext = 199 slots (0..198), V080 = 197.** The stub's 200 = 199 + 1 (the stub's last slot is a
`this-8` thunk, inferred to be its destructor).

Mapping (observed anchors in brackets):
- **No `IRefCounted`.** V080 slots 0 and 1 (AddRef, Release) do not exist. GMod slot 0 is BeginRender (reads the
  thread mode through CMaterialSystem slot 11 and stores the thread-local cell), 1 EndRender. So **GMod = V080 - 2** for
  V080 2..195, i.e. GMod 0..193.
- Anchors: GMod 4 SetRenderTarget calls SetRenderTargetEx (V080 6 -> 124); GMod 5 returns the stub's dummy texture
  (stub slot 5) = GetRenderTarget; 38 CullMode (shader API +0x420 = slot 132); 52/53 CreateStaticMesh/DestroyStaticMesh
  (device slots 22/23); 89 and 94-98 are empty `ret` = Unused3..Unused8 (V080 91, 96-100); 107 `CMatRenderContext::PopRenderTargetAndViewport underflow`;
  112-114 Set{Float,Int,Vector}RenderingParameter (shader API slots 61-63); 115-122 stencil setters (67-74);
  126 `PopCustomClipPlane underflow!`; 141-144 BeginBatch/BindBatch/DrawBatch/EndBatch (`DrawBatch missing m_pBatchMesh`);
  145 GetCallQueue (returns 0 in the hardware context); 153 SetShadowDepthBiasFactors (shader API slot 227);
  165 FogMaxDensity (slot 242); 166 GetCurrentMaterial (jumps to 204); 168 GetCurrentProxy (+0x10); 183-189 Lock/Unlock/AddRef/Release
  RenderData, IsRenderData, PrintfVA, Printf; 190 Knob (returns 0.0f); 191/192 Override{Alpha,Color}WriteEnable;
  193 ClearBuffersObeyStencilEx (shader API slot 253).
- **GMod-only slots 194-198 (5), plus the loss of V080 196 as a separate slot:** 194 forwards to shader API slot 254
  (filter override `(bool bMin, int filter)`); 196 and 197 forward to 255 and 256 (blend overrides); 198 is a `float` getter
  (shader API 257 / cached at +0x1000300 in the queued context) = fog max density. 195 is a no-op in the hardware context but a
  non-trivial synchronising sequence in the queued context (see section 8). Identities of 194/195/196/197 inside the group are
  unresolved. `AsyncCreateTextureFromRenderTarget` (V080 196) has no identifiable body; 195 is the only candidate.
- **Internal extras, 199..228 (30) = `IMatRenderContextInternal` minus the async texture methods (in the TF-branch header order):**
  199-201 Get{Float,Int,Vector}RenderingParameter (shader API 64-66), 202 SwapBuffers, 203/204 Set/GetCurrentMaterialInternal (+8),
  205 GetLightmapPage (+0x18), 206 ForceDepthFuncEquals, 207 InFlashlightMode, 208 BindStandardTexture (bound 0x16), 209 GetLightmapDimensions,
  210 GetBoundMorphFormat, 211 GetRenderTargetEx (`GetRenderTargetEx BAD?`), 212 DrawClearBufferQuad, 213-218 the six `On*` hooks (return true),
  219/220 SyncMatrices/SyncMatrix (empty), 221 ForceHardwareSync, 222/223 BeginFrame/EndFrame, 224 SetFrameTime (+0x268), 225 SetCurrentProxy,
  226 MarkRenderDataUnused (`CMatRenderContext: Trying to clear render data...`), 227 GetCallQueueInternal (queued: returns `this+0x2B0`),
  **228 GMod-only `bool ()`** (hardware: always false; queued: arena usage vs 0xF00000; called by CMaterialSystem slot 120).
  `AsyncMap/AsyncUnmap/AsyncCopyRenderTargetToStagingTexture/TextureManagerUpdate` do not exist.
- 229..235 (7): class-level virtuals of CMatRenderContext (232 `CommitRenderTargetAndViewport underflow?`; 229, 230, 231, 233, 234, 235 not identified).
  The queued vtable is 234 long: 229 is a body, 230-233 are empty.

Queued-only behaviour: slots 199-201, 205-210, 212 print `Called function that cannot be supported` once.

## 6. ITexture and IMaterialVar

**ITexture: GMod = 30 slots (0..29), V080 = 34.** Order is the V080 order with four methods missing:

| GMod | Method | Evidence |
|---|---|---|
| 0-9 | GetName, GetMappingWidth, GetMappingHeight, GetActualWidth, GetActualHeight, GetNumAnimationFrames, IsTranslucent, IsMipmapped, GetLowResColorSample, GetResourceData | CTexture field reads (+0x28/+0x2A/+0x2E/+0x30/+0x36); dummy returns 0x200 and "DummyTexture" |
| 10-14 | IncrementReferenceCount, DecrementReferenceCount, SetTextureRegenerator, Download, GetApproximateVidMemBytes | `Texture '%s' has insane reference count!`; dummy returns 0x40 |
| 15-20 | IsError, IsVolumeTexture, GetMappingDepth, GetActualDepth, GetImageFormat, GetNormalDecodeMode | CTexture +0x2C, +0x32, +0x24 |
| 21-25 | IsRenderTarget, IsCubeMap, IsNormalMap, IsProcedural, DeleteIfUnreferenced | flag bits in +0x18 |
| 26-29 | SwapContents, GetFlags, ForceLODOverride, SaveToFile | 26 compares and swaps two textures; 27 returns +0x18 |
| missing | ClearTexture, CreateRenderTargetSurface (V080 26, 27), CopyToStagingTexture, SetErrorTexture (V080 32, 33) | CTexture slot 26 follows slot 25 directly; slot 30 is already ITextureInternal::Bind |

ITextureInternal adds 22 slots (CTexture 30..51): Bind(sampler, frame, sampler2) at 30 and Bind(sampler) at 31 (overloads are in reverse
declaration order, MSVC style, and 31 jumps to 30), GetReferenceCount, GetReflectivity, SetRenderTarget x2, ReleaseMemory, OnRestore,
SetFilteringAndClampingMode, Precache, CopyFrameBufferToMe, CopyMeToFrameBuffer, GetEmbeddedTexture, GetTextureHandle, the deleting destructor
(44), BindVertexTexture, MarkAsPreloaded, IsPreloaded, MarkAsExcluded, UpdateExcludedState, IsTempRenderTarget, ReloadFilesInList.
Absent versus the TF-branch header: AsyncReadTextureFromFile, AsyncCancelReadTexture, Map, Unmap, Get{Current,Target}Residence,
MakeResident, UpdateLodBias. CDummyTexture has 31 slots; slot 30 returns 0 (class-level, unidentified).

**IMaterialVar: GMod = 31 slots (0..30), identical to V080** including MSVC's reverse ordering of overloads
(`SetVecValue` at 9..12 is x4,x3,x2,(float*,int); `GetVecValueInternal` at 28 is `(float*,int)`, 29 the pointer form).
Evidence: CMaterialVar (0xB3420) 2 returns the symbol word at +0x26, 17 IsDefined tests the type nibble at +0x24,
24 GetOwningMaterial returns the qword at +0x31, 26-30 are the `...Internal` getters; CDummyMaterialVar (0xB6BF0) returns
`DummyMaterialVar`, 1 for GetIntValueInternal, 3 for VectorSizeInternal. Extra class slots: 31 (a thunk calling vtable slot 0),
32 the deleting destructor (CMaterialVar) , 33 (CMaterialVar only, allocator-style body). Unresolved what 31 is.

IMaterial / IMaterialInternal: see `gmod-material.md` (V080 `IMaterial` plus one GMod-only slot 57).

## 7. Other objects materialsystem hosts

- `IShaderSystem` (`ShaderSystem002`): 7 slots at 0xB85D8: GetShaderAPITextureBindHandle (0x48EC0), BindTexture x2 (0x480E0, 0x48110), TakeSnapshot
  (0x4B3B0), DrawSnapshot (0x48B00), IsUsingGraphics (0x49E40), CanUseEditorMaterials (0x48140, forwards to CMaterialSystem slot 140).
  Same 7 methods as the TF-branch `IShaderSystem`. The primary CShaderSystem table (0xB8520, 22) is
  IShaderInit + IShaderSystemInternal; not mapped slot by slot (slot 11 returns 0x1E, slot 10 indexes the state string table at 0xDB660).
- `IShaderDLL` (`ShaderDLL004`): 6 slots (Connect(factory, bIsMaterialSystem) 0x6A740 which asks the factory for `MaterialSystemHardwareConfig012`,
  Disconnect(bool) 0x6A7F0, ShaderCount 0x2D3C0, GetShader 0x6A820, plus two class thunks).
- `IColorCorrectionSystem`: 29 slots, equals the SDK.
- `IMaterialSystemStub`: IMaterialSystem (129) + `SetRealMaterialSystem` at 129. Bodies are no-ops; it keeps the real system in +0x10.
- `IShaderUtil` (0xB0E00, 36, `gmod-vtables.md`): GetConfig, drawing hooks `OnDrawMesh x2`, etc.; shaders and the shader API call it through `[0xDB058]`.
- Meshes handed out by the context: IMesh 27 slots, IVertexBuffer 11, IIndexBuffer 13 (`gmod-vtables.md`). CMatQueuedMesh (0xB3FC8, 28 + 0xB40B0, 13) wraps
  them for the queued context; CDummyMesh (0xB7CB8) is the stub.

## 8. Threading: queued mode and the call queue

Observed objects: `CMatQueuedRenderContext` (RTTI vtable 0xB0148, 234 slots, constructed in the CMaterialSystem ctor at 0x16040..0x1608C; each instance is
0x1000368 bytes = base context + a 16 MiB arena), `CMatRenderContext` (hardware path), `CMatCallQueue` (embedded at ctx+0x2B0, handed out by slot 227),
`CJob` (0xB1098) / `CFunctorJob` (0xB10F8), `CThreadAcquire` (0xB26D0) / `CThreadRelease` (0xB29F0), `CMaterial_QueueFriendly` (0xADC40),
`CMatQueuedMesh`, and **98 `CMemberFunctor0..14/6` classes** (RTTI 0xAEFC0..0xB4910) that are the queued calls: 56 are members of `IMatRenderContext` via
`CMatRenderContextBase`, the rest queue IMesh, IShaderAPI, IColorCorrectionSystem, CMaterialVar, IMaterialInternal, ITextureInternal and COcclusionQueryMgr calls.
All functor argument shapes are in the RTTI names (e.g. `CMemberFunctor14<..., IMaterial*, int x4, float x4, int x2, void*, int x2>` is the
DrawScreenSpaceRectangle-like 14-argument call).

Mechanics (observed): a queued method fetches `[ctx+0x10002C8]` (the current arena block header) and `[ctx+0x10002D8]`, checks
`used + size <= 0x1000000`, bump-allocates a 0x18/0x20-byte functor (vptr = one of the functor vtables), stores `this`/arguments and appends it through
the list routine at 0x11430. If the 16 MiB arena is exhausted, the string at 0xAC3F8 (`CMatRenderCallQueue out of memory!`) is the failure path and
`CMatQueuedRenderContext::AllocVertices failed. Something is trying to render far too many things!` guards vertex allocation.
`mat_report_queue_status` prints `%d calls queued for %d bytes in parameters and overhead, %d bytes verts, %d bytes indices, %d bytes other` (0x19C50).

Thread mode (observed, `qms.h` for the exact gate): `mat_queue_mode` help text `-1=default, 0=synchronous single thread, 2=queued multithreaded`.
CMaterialSystem::EndFrame (slot 38, 0x1ACE0) selects the mode at the end of each frame from `mat_queue_mode` and the GMod-only switch at `[0xE5818]`.
AllowThreading is slot 118 (0x184F0). SetThreadMode (slot 10) stores the ideal mode at +0x2002EB8. Strings: `Queued Material System: ENABLED!/DISABLED!`,
`-threads`, `Can't force single thread from within thread!`, `Forcing queued mode off!`, `Handling alt-tab in queued mode!`, thread names
`MatQueue`, `Mat_ThreadedEndframe`, `ThreadExecuteQueuedContext`, timing lines `CMaterialSystem::ThreadRelease/ThreadAcquire: %0.2fms`.
`Lock`/`Unlock` (slots 102/103) are the acquire/release pair used by Uncache, the device manager calls and queued slot 195.

Queued-context behaviour: `BeginRender` (slot 0) first calls CMaterialSystem slot 120 and then increments a nesting count at ctx+0x10002E0; `EndRender` (slot 1)
decrements it and, at zero, queues the pending call list (`mov r9,[ctx+0x10002D8]` ... list append). Queued slot 195 queues a no-argument functor, takes Lock, runs the
helper at 0x2FEE0 with 0, takes Unlock and jumps to 0x31340: a flush-and-wait. Queued slot 228 returns true when the arena usage is above 0xF00000 bytes
(or an internal count difference), which makes slot 120 flush with the warning string.

Inferred (not traced): the worker thread runs `ThreadExecuteQueuedContext` on the idle queued context, swapped at EndFrame
(`m_iCurQueuedContext` at +0x2002EB0, value 0/1), and `m_pRenderContext` (thread-local) points at the queued context while queued mode is on, so
`GetRenderContext` returns the queued context on the game thread and the hardware context on the render thread.

## 9. What other GMod DLLs reach

Every DLL below has the interface strings as code references (rip-relative loads), counted with a scan of all executable sections. A reference proves a string
is used for a factory lookup, not that the interface is called at run time.

| DLL | Strings with code references (count) |
|---|---|
| engine.dll | `VMaterialSystem080` (7), `MaterialSystemHardwareConfig012` (2), `VEngineCvar004` (2), `VStudioRender025` (3), `DebugTextureInfo001`, `VBAllocTracker001`, `COLORCORRECTION_VERSION_1` |
| garrysmod\bin\win64\client.dll | `VMaterialSystem080` (2), `MaterialSystemHardwareConfig012`, `VMaterialSystemStub001` (1, only client), `VStudioRender025`, `VEngineCvar004`, `DebugTextureInfo001`, `VBAllocTracker001`, `COLORCORRECTION_VERSION_1` |
| studiorender.dll | `VMaterialSystem080`, `MaterialSystemHardwareConfig012`, `DebugTextureInfo001`, `VBAllocTracker001`, `COLORCORRECTION_VERSION_1`, `VEngineCvar004`, `VStudioRender025` (2, its own export) |
| vguimatsurface.dll | same set as studiorender (one reference each, including `VStudioRender025`) |
| stdshader_dx9.dll, game_shader_generic_garrysmod.dll | `ShaderSystem002`, `MaterialSystemHardwareConfig012`, `VMaterialSystemConfig002`, `VEngineCvar004`, `ShaderDLL004` (served from their own `CreateInterface`) |
| shaderapidx9.dll | `VMaterialSystem080` (1), `VShaderUtil001` (2), `ShaderApi030`, `ShaderDevice001`, `ShaderDeviceMgr001`, `ShaderShadow010` (it exports these), `MaterialSystemHardwareConfig012`, `DebugTextureInfo001` (2), `VBAllocTracker001`, `COLORCORRECTION_VERSION_1`, `VEngineCvar004` |
| launcher, GameUI, vgui2, datacache, menusystem, resources, lua_shared (strings present) | the engine/studiorender set; `VMaterialSystem080` + `MaterialSystemHardwareConfig012` + `VEngineCvar004` + `DebugTextureInfo001` + `VBAllocTracker001` + `COLORCORRECTION_VERSION_1` + `VStudioRender025` |

Engine call sites that use GMod-only slots (observed, material system global loaded from a rip-relative cell): `call [rax+0x3E0]` (slot 124) with a string
argument at engine 0x755E1 and 0x7943C; `call [r8+0x3D0]` (slot 122) with a non-null pointer at engine 0xF7746 and 0xF78D4; slots 125 and 128 (`[+0x3E8]`, `[+0x400]`)
at engine 0x168D45, 0x189ADD, 0x1DCEB9 (slot 125 with a bool in `dl`) and 0xFF269/0x10000F (slot 128; several of the `[+0x400]` hits are other classes).
These are leads only: the receiver was not proven to be the material system in every case.

## 10. Notes for a replacement

1. Keep the 129-slot IMaterialSystem shape, not V080's 130. Calls from the engine to slots >= 106 use the GMod numbers.
2. IMatRenderContext has no AddRef/Release at 0/1. Do not inherit `IRefCounted`.
3. Provide the 17 IMaterialSystemInternal slots (129..145) and the 30 internal render-context slots (199..228) because the shader API (shaderapidx9.dll) and
   stdshader DLLs call them through these numbers (see `gmod-vtables.md` for `DrawMesh`, `IsUsingVertexID`).
4. ITexture is 30 slots (no ClearTexture/CreateRenderTargetSurface/CopyToStagingTexture/SetErrorTexture), IMaterialVar is 31, IMaterial is 58 (`gmod-material.md`).
5. `VShaderUtil001` is offered through a factory callback, not CreateInterface. `VMaterialSystemStub001` and `COLORCORRECTION_VERSION_1` must be registered.
6. `MaterialSystem_Config_t` is 0x7C bytes.

## 11. Unknowns (open questions)

1. Names, signatures and callers of the GMod-only IMaterialSystem slots 120, 121, 122, 123, 124, 125 and 128 (only bodies are known; 122/124 look like missing-material list
   operations, inferred from the +0x3C0 tree and the engine call sites).
2. Whether slot 128 is really `OverrideRenderTargetAllocation` (the signature fits, the byte it writes does not match slots 82/87), and whether the RTFB size
   overrides, `GetDisplayDeviceName`, `NewTextureCompositor` and `AsyncFindTexture` are truly absent or exposed some other way.
3. Whether any engine/client code still expects `CreateRenderContext`/`SetRenderContext` (none in this DLL: they do not exist).
4. Identity of IMatRenderContext slot 195 and which of 194/196/197 is which; whether `AsyncCreateTextureFromRenderTarget` exists at all.
5. Slot 228 of the render context (semantics beyond the usage test), the class-level slots 229-235, slot 146 of CMaterialSystem and CMaterialVar slots 31/33, CDummyTexture slot 30.
6. Bodies of CMaterialSystem slots 4, 65-67, 69, 70, 72-77, 108, 117 were identified by position and neighbours, not read in full.
7. How the render thread is chosen and woken (the worker thread loop was not traced); the exact arena/list layout of `CMatCallQueue` (offsets above are accessors only).
8. Slot-by-slot mapping of CShaderSystem (22), CShaderDLL (6), CTextureManager (39), CMorphMgr (17), CMatRenderContextBase's purecall slots and CDummyMaterialSystem 130..147.
9. The meaning of the CMaterialSystem byte at +0x08 and of `[0x20EA488]` (inferred error material).
10. Which engine/client call sites really call which slot (section 9 lists leads, not an enumeration).
11. The data export `cvar` (0x2108A68) versus the cell the create fn reads (0x2108A70): same pointer or two separate cells.
