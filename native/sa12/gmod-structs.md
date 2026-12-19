# GMod x64 shared data structures vs the reference headers

Binaries: `GarrysMod\bin\win64\shaderapidx9.dll`, `materialsystem.dll`, `garrysmod\bin\win64\client.dll`
(image base 0x180000000; all addresses are RVAs). "Reference" means the MSVC x64 layout of the sdk2013 headers
(`layout.txt`, produced from `layout.cpp`). Labels: **observed** = read directly from code; **inferred** = concluded.

## Summary

| Struct | GMod x64 | Reference x64 | Result |
|---|---|---|---|
| `VertexDesc_t` | 0xF0 | 0xF0 | identical (observed in shaderapidx9, materialsystem and client) |
| `IndexDesc_t` | 0x18 | 0x18 | identical |
| `MeshDesc_t` | 0x108 (IndexDesc_t base at +0xF0) | 0x108 | identical |
| `VertexFormat_t` bit layout | as reference | | identical |
| `GetVertexElementSize` (48 elements, compressed + uncompressed) | as reference, UBYTE4 combined normals | | identical |
| `CMeshBuilder` / `CVertexBuilder` / `CIndexBuilder` | as reference | | identical (client and materialsystem) |
| `MaterialSystem_Config_t` | **0x7C** | 0x80 | **`m_nVRModeAdapter` (ref +0x7C) is absent**; every other field at the reference offset |
| `ShaderDisplayMode_t` | 0x18 | 0x18 | identical |
| `ShaderDeviceInfo_t` | 0x38, bitfield byte +0x34 | 0x38 | identical |
| `MaterialAdapterInfo_t` | 0x220 | 0x220 | identical |

The only layout difference found is the missing trailing `m_nVRModeAdapter` in `MaterialSystem_Config_t`.
A shader API only reads that struct through `IShaderUtil::GetConfig()`, so the difference matters only if our code
copies, compares or allocates the struct by `sizeof`. Use a local copy of the struct without the last field, or
`static_assert(sizeof == 0x7C)` against a GMod-specific definition.

---

## 1. VertexDesc_t / IndexDesc_t / MeshDesc_t

### GMod layout (matches the reference)

| Off | Field | Off | Field |
|---|---|---|---|
| 0x00 | m_VertexSize_Position | 0x58 | m_pPosition |
| 0x04 | m_VertexSize_BoneWeight | 0x60 | m_pBoneWeight |
| 0x08 | m_VertexSize_BoneMatrixIndex | 0x68 | m_pBoneMatrixIndex |
| 0x0C | m_VertexSize_Normal | 0x70 | m_pNormal |
| 0x10 | m_VertexSize_Color | 0x78 | m_pColor |
| 0x14 | m_VertexSize_Specular | 0x80 | m_pSpecular |
| 0x18 | m_VertexSize_TexCoord[8] | 0x88 | m_pTexCoord[8] |
| 0x38 | m_VertexSize_TangentS | 0xC8 | m_pTangentS |
| 0x3C | m_VertexSize_TangentT | 0xD0 | m_pTangentT |
| 0x40 | m_VertexSize_Wrinkle | 0xD8 | m_pWrinkle |
| 0x44 | m_VertexSize_UserData | 0xE0 | m_pUserData |
| 0x48 | m_ActualVertexSize | 0xE8 | m_nFirstVertex |
| 0x4C | m_CompressionType | 0xEC | m_nOffset |
| 0x50 | m_NumBoneWeights (+4 pad) | 0xF0 | end (sizeof 0xF0; no DEBUG_WRITE_COMBINE fields) |

IndexDesc_t: 0x00 m_pIndices, 0x08 m_nOffset, 0x0C m_nFirstIndex, 0x10 m_nIndexSize (byte), size 0x18.
MeshDesc_t: VertexDesc_t at 0, IndexDesc_t at 0xF0 (m_pIndices +0xF0, m_nOffset +0xF8, m_nFirstIndex +0xFC,
m_nIndexSize +0x100), size 0x108.

### Evidence

**ComputeVertexDesc is out of line in GMod**: `shaderapidx9!0x5A60` (called through the jump stub 0x5F80) with
`(rcx = pBuffer, rdx = VertexFormat_t, r8 = desc)`. Observed field by field:
- `and edx,400h` / `setne` / `mov [r14+4Ch],eax`: m_CompressionType at +0x4C from VERTEX_FORMAT_COMPRESSED (0x400).
- `test r12b,1` then `mov [r14+58h],r13`: m_pPosition +0x58, size 12, size slot &desc+0. `test r12b,40h` (wrinkle):
  m_pWrinkle = pBuffer+0xC stored at +0xD8, size slot &desc+0x40, offset becomes 0x10 (wrinkle 4 bytes).
  Absent: pointer = static dummy 0xA35E0 and the size is zeroed.
- `shr rax,0Bh; and eax,7; mov [r14+50h],eax`: m_NumBoneWeights +0x50 from bits 11-13.
- `test r12b,r12b; jns` (bit 7, VERTEX_BONE_INDEX): m_pBoneWeight +0x60 (size 4 compressed, 8 uncompressed; slot +4),
  m_pBoneMatrixIndex +0x68 (4 bytes; slot +8). Absent: `mov qword [r14+4],0` zeroes both sizes.
- bit 1 normal: +0x70, size 4 compressed / 12 uncompressed, slot +0xC. bit 2 color: +0x78, 4, slot +0x10.
  bit 3 specular: +0x80, 4, slot +0x14.
- Texcoord loop i = 0..7: `lea ecx,[r8*2+11h]; add ecx,r8d; shr rdx,cl; and edx,7` (shift 17+3i), pointer
  +0x88+8i, size slot +0x18+4i, element = `{16,24,32,40}[n-1] + i` (table at rdata 0x7B110 = 16,24,32,40).
- bit 4 tangent S: +0xC8, 12 bytes, slot +0x38. bit 5 tangent T: +0xD0, 12, slot +0x3C.
- `shr rax,0Eh; and eax,7`: user data size from bits 14-16, element `n+0Bh` (USERDATA1 = 12), sized by
  GetVertexElementSize 0x5FA0, pointer +0xE0, slot +0x44.
- `shr r12,9; not r12b; test r12b,1; cmp esi,10h; jle; add esi,0Fh; and esi,0FFFFFFF0h`: 16-byte rounding
  unless VERTEX_FORMAT_USE_EXACT_FORMAT (0x200), only when > 16 bytes. Then `mov [r14+48h],esi`
  (m_ActualVertexSize) and every recorded size slot is set to it. Same as the reference.

**CVertexBufferDx8::Lock** (`0xBDF0`, vtable 0x7B550 slot 7): on failure `mov qword ptr [r14+0E8h],rbp`
(m_nFirstVertex and m_nOffset zeroed together); on success `mov [r14+0E8h]` = position / vertex size or 0,
`mov [r14+0ECh]` = byte offset. Observed.

**CIndexBufferDx8::Lock** (`0xB530`, vtable 0x7B5B0 slot 7): `mov [rsi],rax` (m_pIndices),
`cmp dword [rbx+18h],0; setne al; inc al; mov [rsi+10h],al` (m_nIndexSize = 1 for 16-bit, 2 for 32-bit),
`[rsi+0Ch]` m_nFirstIndex, `[rsi+8]` m_nOffset. Observed.

**CMeshDX8::LockMesh** (`0xC370`, vtable 0x7B7F8 slot 18): `lea rax,[rdi+0F0h]` passed as the IndexDesc_t to the
index lock; with no index buffer: `mov byte ptr [rdi+100h],0` and `mov [rdi+0F0h],&dummy`. Vertex part at `0xC420`
writes `[rsi+0E8h]` then calls ComputeVertexDesc 0x5A60. Observed.

**Consumers (CMeshBuilder inline code)**, which is what our shader API must satisfy:
- materialsystem.dll function at 0x36230 (frame `rbp = rsp+0x100`, MeshDesc_t at `rsp+0x30`): LockMesh
  `call [rax+90h]` with `r9 = rsp+30h`; then copies exactly 0xF0 bytes (8+7 movups pairs) into the
  CVertexBuilder; reads desc+0xE8 (m_nFirstVertex -> index offset), desc+0xF0 (m_pIndices), byte desc+0x100
  (m_nIndexSize), desc+0xEC (m_nOffset), desc+0x50 (m_NumBoneWeights), desc+0x4C, desc+0x58/0x70 (position,
  normal pointers). Vertex advance code adds `m_VertexSize_*` at builder +0/+0xC/+0x10/+0x18..0x34/+0x38/+0x3C to
  the current pointers. Observed.
- client.dll CMeshBuilder::Begin (out of line, around 0xB6CDA): `mov r9,rbp` (this = MeshDesc_t) to LockMesh,
  m_pMesh at this+0x108, CIndexBuilder at +0x118 (`m_pIndices <- [rbp+0F0h]`, `m_nIndexSize <- byte [rbp+100h]`,
  `m_nIndexOffset <- [rbp+0E8h]`), CVertexBuilder at +0x158. client CVertexBuilder::AttachBegin `0xB6AB0`: copies
  0xF0 bytes, `[rcx+4Ch]` compression, `[rcx+50h]` bone weights, `m_nBufferOffset <- [r9+0ECh]`,
  `m_nBufferFirstVertex <- [r9+0E8h]`. Observed. CMeshBuilder/CVertexBuilder/CIndexBuilder member offsets
  match the reference x64 layout too.

## 2. VertexFormat_t bits and element sizes

All observed in 0x5A60 / 0x5FA0 (shaderapidx9). VertexFormat_t is 64-bit (`shr rdx,cl` on the full register).

| Item | GMod | Reference |
|---|---|---|
| VERTEX_POSITION/NORMAL/COLOR/SPECULAR | 0x1/0x2/0x4/0x8 | same |
| VERTEX_TANGENT_S/T | 0x10/0x20 | same |
| VERTEX_WRINKLE | 0x40 | same |
| VERTEX_BONE_INDEX | 0x80 | same |
| VERTEX_FORMAT_USE_EXACT_FORMAT | 0x200 | same |
| VERTEX_FORMAT_COMPRESSED | 0x400 (`and edx,400h`; DrawMesh `(fmt>>10)&1`) | same |
| VERTEX_BONE_WEIGHT_BIT | 11 (`shr 0Bh; and 7`) | 11 |
| USER_DATA_SIZE_BIT | 14 (`shr 0Eh; and 7`) | 14 |
| TEX_COORD_SIZE_BIT | 17, stride 3, 8 coords | 17 |

Element sizes: uncompressed jump table at shaderapidx9 0x5EBC (48 entries, VERTEX_ELEMENT_POSITION..TEXCOORD4D_7)
decodes to `12,12,4,4,12,12,4,4, 4,8,12,16, 4,8,12,16, 4x8, 8x8, 12x8, 16x8`, which is the reference table
exactly. No extra vertex elements (`cmp edx,2Fh` bounds the table at 48). Compressed overrides (0x5FA0 and the
inlined copy at 0x5C8F): NORMAL (1) -> 4, BONEWEIGHTS1/2 (8/9) -> 4, USERDATA4 (15) -> 0; that is the reference
`COMPRESSED_NORMALS_COMBINEDTANGENTS_UBYTE4` variant (normal + tangent in one UBYTE4).

## 3. MaterialSystem_Config_t

### GMod layout

| Off | Field | Evidence |
|---|---|---|
| 0x00 | m_VideoMode {Width, Height, Format, RefreshRate} (16) | init writes 640 @+0, 480 @+4, 60 @+0xC |
| 0x10 | m_fMonitorGamma, GammaTVRangeMin, Max, Exponent | init movaps from rdata 0xB7E10 = 2.2, 16, 255, 2.5 |
| 0x20 | m_bGammaTVEnabled | init 0 |
| 0x24 | m_nAASamples | init 1 |
| 0x28 | m_nForceAnisotropicLevel | |
| 0x2C | skipMipLevels | |
| 0x30 | dxSupportLevel | shaderapi reads `[rax+30h]` after GetConfig (many sites, e.g. 0x48F3) |
| 0x34 | m_Flags | init 0x268 (= NO_WAIT_FOR_VSYNC, FORCE_TRILINEAR, FORCE_HWSYNC, ENABLE_PARALLAX); shaderapi 0x4E6E reads `[rax+34h]` |
| 0x38 | bEditMode | |
| 0x39 | proxiesTestMode | |
| 0x3A | bCompressedTextures | init 1 |
| 0x3B | bFilterLightmaps | init 1 |
| 0x3C | bFilterTextures | init 1 |
| 0x3D | bReverseDepth | shaderapi 0x11A53, 0x2A229.. `cmp byte [rax+3Dh]` |
| 0x3E | bBufferPrimitives | init 1; shaderapi 0x90DB |
| 0x3F | bDrawFlat | |
| 0x40 | bMeasureFillRate | shaderapi 0x276A1 |
| 0x41 | bVisualizeFillRate | shaderapi 0x276B4 |
| 0x42 | bNoTransparency | |
| 0x43 | bSoftwareLighting | |
| 0x44 | bAllowCheats | |
| 0x45 | nShowMipLevels | |
| 0x46 | bShowLowResImage | |
| 0x47 | bShowNormalMap | |
| 0x48 | bMipMapTextures | init 1; shaderapi caches the config pointer in 0xA7C98 and reads `byte [rax+48h]` (0x200E5) |
| 0x49 | nFullbright | |
| 0x4A | m_bFastNoBump | |
| 0x4B | m_bSuppressRendering | shaderapi DrawMesh 0x153BA / 0x154C3 |
| 0x4C | bShowSpecular | init 1 |
| 0x4D | bShowDiffuse | init 1 |
| 0x50 | m_nReserved | |
| 0x54 | m_SlopeScaleDepthBias_Normal | shaderapi 0x113BA reads `[rax+54h]` / `[rax+5Ch]` |
| 0x58 | m_DepthBias_Normal | |
| 0x5C | m_SlopeScaleDepthBias_Decal | init movups from rdata 0xB7E20 = -0.5, -262144, 0.5, 262144 |
| 0x60 | m_DepthBias_Decal | |
| 0x64 | m_SlopeScaleDepthBias_ShadowMap | |
| 0x68 | m_DepthBias_ShadowMap | |
| 0x6C | m_WindowedSizeLimitWidth | init 1280 |
| 0x70 | m_WindowedSizeLimitHeight | init 1024 |
| 0x74 | m_nAAQuality | |
| 0x78 | m_bShadowDepthTexture | shaderapi 0x4A8C `cmp byte [rax+78h]` |
| 0x79 | m_bMotionBlur | |
| 0x7A | m_bSupportFlashlight | init 1 |
| 0x7B | pad | |
| **0x7C** | **end: sizeof = 0x7C. No m_nVRModeAdapter** | see below |

### Evidence for the size difference (observed)
- materialsystem `0x1F090` (CMaterialSystem::OverrideConfig): `mov r8d,7Ch` then memcmp of the caller's config with
  g_config (0xDB080). sizeof(MaterialSystem_Config_t) = 0x7C.
- materialsystem `0x41D40` (constructor of a function-local static config at 0x20F53E0, inlined): zeroes and fills
  0x20F53E0..0x20F545B; the next dword, 0x20F545C, is that static's thread-safe-init guard (`cmp [..545Ch],eax`
  against the TLS epoch, `call 0x7AB08` / `0x7AAA8`). The reference constructor's `m_nVRModeAdapter = -1` store is
  absent.
- g_config (0xDB080): code writes `dword [0xDB0F8]` (+0x78, the three trailing bools + pad) and reads
  `byte [0xDB0F8]`; nothing addresses 0xDB0FC.
- `MATSYS_VIDCFG_FLAGS_VR_MODE` (bit 17) is presumably unused as well (inferred, not checked).

Note: the brief mentioned `m_nShadowFilterMode`. That field is not in the reference struct, and nothing in GMod's
config suggests it exists (the layout is fully accounted for above). Shadow filter mode in this engine generation
comes from `IMaterialSystemHardwareConfig::GetShadowFilterMode()`, not the config.

## 4. ShaderDisplayMode_t / ShaderDeviceInfo_t (match the reference)

ShaderDisplayMode_t (0x18): 0x00 m_nVersion, 0x04 m_nWidth, 0x08 m_nHeight, 0x0C m_Format,
0x10 m_nRefreshRateNumerator, 0x14 m_nRefreshRateDenominator.
- CShaderDeviceMgrDx8::GetModeInfo `0x26AD0` / GetCurrentModeInfo `0x269D0` (vtable 0x7F050 slots 9/10): write
  +4 width, +8 height, +0xC format, +0x10 refresh, `mov dword [rbx+14h],1` denominator. Observed.

ShaderDeviceInfo_t (0x38): 0x00 m_nVersion, 0x04 m_DisplayMode (0x18), 0x1C m_nBackBufferCount, 0x20 m_nAASamples,
0x24 m_nAAQuality, 0x28 m_nDXLevel, 0x2C m_nWindowedSizeLimitWidth, 0x30 m_nWindowedSizeLimitHeight,
0x34 bitfield byte: bit0 m_bWindowed, bit1 m_bResizing, bit2 m_bUseStencil, bit3 m_bLimitWindowedSize,
bit4 m_bWaitForVSync, bit5 m_bScaleToOutputResolution, bit6 m_bProgressive, bit7 m_bUsingMultipleWindows.
- CShaderDeviceMgrDx8::SetMode `0x27F60` (slot 12): `mov edi,[r9+28h]` (m_nDXLevel), copies 0x30 + 8 = 0x38 bytes
  of the info to the stack before forwarding it. Observed.
- SetPresentParameters (function at ~0x28110, D3DPRESENT_PARAMETERS at this+0x48): `byte [rdi+34h] & 1` ->
  Windowed (pp+0x28); `movsx byte [rdi+34h]; sar 7; and 2; inc` -> SwapEffect COPY/DISCARD from bit7;
  `shl cl,2 ... and 10h` stencil from bit2; `cmp [rdi+28h],50h` DX level; `[rdi+10h]` display format;
  `[rdi+8]/[rdi+0Ch]` width/height; `test byte [rdi+34h],10h` vsync -> PresentationInterval (pp+0x3C);
  `[rdi+14h]/[rdi+18h]` refresh numerator/denominator; `test al,2` resizing, `test al,8` limit size with
  `[rdi+2Ch]/[rdi+30h]`; `[rdi+20h]` AA samples. Observed.

## 5. MaterialAdapterInfo_t (matches the reference)

0x000 m_pDriverName[512], 0x200 m_VendorID, 0x204 m_DeviceID, 0x208 m_SubSysID, 0x20C m_Revision,
0x210 m_nDXSupportLevel, 0x214 m_nMaxDXSupportLevel, 0x218 m_nDriverVersionHigh, 0x21C m_nDriverVersionLow;
size 0x220.
- CShaderDeviceMgrDx8::GetAdapterInfo `0x268F0` (slot 6): copies 4 x 0x80 + 0x20 = 0x220 bytes from the per-adapter
  caps record (stride 0x2E0, MaterialAdapterInfo_t at its start). Observed.
- Adapter enumeration at ~0x24DE7: `strncpy(info, ident.Description, 200h)`, then +0x200..+0x20C <- VendorId,
  DeviceId, SubSysId, Revision; +0x218 <- DriverVersion.HighPart; +0x21C <- LowPart. 0x23CA9/0x23CCB write
  +0x214 / +0x210 (max / current DX level). SetMode reads `[rcx+rax+210h]` / `+214h`. Observed.
