# GMod x64 IVTFTexture vtable and CPixelWriter layout vs the reference headers

Binaries: `GarrysMod\bin\win64\materialsystem.dll` and `shaderapidx9.dll` (image base 0x180000000). Addresses are RVAs.
Reference: `sdk2013\public\vtf\vtf.h`, `sdk2013\public\pixelwriter.h`, `sdk2013\vtf\cvtf.h`, compiled with MSVC x64
(`/d1reportSingleClassLayoutXV` on a class derived from IVTFTexture, plus a call test for the overload order).

Labels: **observed** = read directly from code; **inferred** = concluded from surrounding evidence.

---

## 1. IVTFTexture

### Where the class lives

- RTTI `.?AVCVTFTexture@@` exists in materialsystem.dll, engine.dll, vrad_dll.dll and vtex_dll.dll (statically linked vtf lib).
  The object passed to `TexImageFromVTF` is created by materialsystem. Observed.
- materialsystem.dll: `CVTFTexture` vtable **0xBA3E0, 55 entries**; `IVTFTexture` vtable 0xBA228, **54 entries**
  (dtor + 53 `_purecall`). engine.dll has the same counts (0x437C50 / 0x437A98). Observed.

### Reference compiled order (56 slots)

MSVC places the three `ImageData` overloads together at the position of the first declaration, in **reverse**
declaration order. Verified by compiling `p->ImageData()`, `(f,f,m)`, `(f,f,m,x,y,z)`: they call +0x138, +0x130, +0x128. Observed.
`UpdateOrCreate` ... `ReleaseImageMemory` and the second `FileSize` overload are X360-only and do not exist on PC.

### Result: GMod = reference slots 0-53, then ends

GMod's IVTFTexture is the pre-streaming (2007-era) interface: it **lacks `UnserializeEx` (ref 54) and
`GetMipmapRange` (ref 55)**. No insertions, no reorders in 0-53. Slot 54 of CVTFTexture is a class-only virtual
(`NormalizeTopMipLevel`), not part of the interface.

| Slot | Offset | Method | GMod body evidence (CVTFTexture, 0xBA3E0) |
|---|---|---|---|
| 0 | 0x00 | ~IVTFTexture (deleting dtor) | |
| 1 | 0x08 | Init | |
| 2 | 0x10 | SetBumpScale | `movss [rcx+4Ch],xmm1` (BumpScale field) |
| 3 | 0x18 | SetReflectivity | copies 3 dwords to +0x40 |
| 4 | 0x20 | InitLowResImage | writes +0x5C/+0x60/+0x58 (low-res w/h/fmt) |
| 5 | 0x28 | SetResourceData | `and edx,0FFFFFFh`, NULL data check |
| 6 | 0x30 | GetResourceData | FindResourceEntry, flag 0x2000000 test |
| 7 | 0x38 | HasResourceEntry | FindResourceEntry != NULL |
| 8 | 0x40 | GetResourceTypes | walks m_arrResourcesInfo (+0xA0, count +0xB0) |
| 9 | 0x48 | Unserialize | large; called by CTexture header load |
| 10 | 0x50 | Serialize | string "*** Unable to serialize... have no image data!" |
| 11 | 0x58 | LowResFileInfo | resource lookup, type 1 |
| 12 | 0x60 | ImageFileInfo | resource lookup, type 0x30 |
| 13 | 0x68 | FileSize(int nMipSkipCount) | resource lookup, type 0x30 |
| 14 | 0x70 | **Width** | dword +0x10 |
| 15 | 0x78 | **Height** | dword +0x14 |
| 16 | 0x80 | **Depth** | dword +0x18 |
| 17 | 0x88 | **MipCount** | dword +0x20 |
| 18 | 0x90 | **RowSizeInBytes**(mip) | max(w>>mip,1) * bytes-per-pixel(fmt +0x1C) |
| 19 | 0x98 | **FaceSizeInBytes**(mip) | uses w and h >> mip |
| 20 | 0xA0 | **Format** | dword +0x1C |
| 21 | 0xA8 | **FaceCount** | dword +0x24 |
| 22 | 0xB0 | **FrameCount** | dword +0x28 |
| 23 | 0xB8 | **Flags** | dword +0x30 |
| 24 | 0xC0 | BumpScale | float +0x4C |
| 25 | 0xC8 | LowResWidth | dword +0x5C |
| 26 | 0xD0 | LowResHeight | dword +0x60 |
| 27 | 0xD8 | LowResFormat | dword +0x58 |
| 28 | 0xE0 | Reflectivity | `lea rax,[rcx+40h]` |
| 29 | 0xE8 | **IsCubeMap** | `(flags >> 14) & 1` (TEXTUREFLAGS_ENVMAP 0x4000) |
| 30 | 0xF0 | IsNormalMap | `(flags >> 7) & 1` (TEXTUREFLAGS_NORMAL 0x80) |
| 31 | 0xF8 | IsVolumeTexture | `depth > 1` |
| 32 | 0x100 | **ComputeMipLevelDimensions**(mip,&w,&h,&d) | w/h/d >> mip, clamped to 1 |
| 33 | 0x108 | ComputeMipSize | calls slot 32 then GetMemRequired |
| 34 | 0x110 | ComputeMipLevelSubRect | mip 0 copies the rect, else scales |
| 35 | 0x118 | ComputeFaceSize(start mip) | tail-jump with format |
| 36 | 0x120 | ComputeTotalSize | facesize * faces * frames |
| 37 | 0x128 | **ImageData(frame, face, mip, x, y, z)** | calls slots 19, 18, 38 |
| 38 | 0x130 | **ImageData(frame, face, mip)** | offset helper + `[rcx+38h]` |
| 39 | 0x138 | ImageData() | `mov rax,[rcx+38h]` |
| 40 | 0x140 | LowResImageData | qword +0x68 |
| 41 | 0x148 | ConvertImageFormat | |
| 42 | 0x150 | GenerateSpheremap | |
| 43 | 0x158 | GenerateHemisphereMap | |
| 44 | 0x160 | FixCubemapFaceOrientation | |
| 45 | 0x168 | GenerateMipmaps | |
| 46 | 0x170 | PutOneOverMipLevelInAlpha | |
| 47 | 0x178 | ComputeReflectivity | |
| 48 | 0x180 | ComputeAlphaFlags | |
| 49 | 0x188 | ConstructLowResImage | |
| 50 | 0x190 | PostProcess | |
| 51 | 0x198 | MatchCubeMapBorders | |
| 52 | 0x1A0 | SetAlphaTestThreshholds | `movss [rcx+90h]` ... |
| 53 | 0x1A8 | SetPostProcessingSettings | zeroes 0x20 bytes at +0x100, copies min(size,0x20) from the options struct, stores 0x20 |
| (54) | 0x1B0 | *CVTFTexture::NormalizeTopMipLevel* (class-only) | tests flag 0x80, ComputeMipLevelDimensions(0), loops frames (+0x28) x faces (+0x24), ImageData(f,face,0), normalize(w*h*d): exact match of vtf.cpp:2502 |
| none | | ~~UnserializeEx~~ (ref 54) | absent |
| none | | ~~GetMipmapRange~~ (ref 55) | absent |

Slots 0-53: observed (bodies above, plus the call-site pins below). Slot 54 identity: inferred from a body that
matches `NormalizeTopMipLevel` line for line; the absence of UnserializeEx/GetMipmapRange from the interface is
observed (the IVTFTexture vtable has exactly 54 entries, and slot 54 of CVTFTexture is neither function).

### Differences from the reference

- **Removed:** `UnserializeEx` (ref slot 54) and `GetMipmapRange` (ref slot 55). Observed.
- No insertions, no reorders, no other removals in slots 0-53. Observed.
- **Consequence for our TexImageFromVTF:** never call `GetMipmapRange` (slot 55 does not exist; slot 54 would run
  NormalizeTopMipLevel on the texture, i.e. modify its pixel data). Upload mips `0 .. levelCount-1`, which is what
  GMod's own shaderapidx9 does (below). Do not call `UnserializeEx` either.

### CVTFTexture fields read by the getters (observed, useful for debugging only)

+0x10 width, +0x14 height, +0x18 depth, +0x1C format, +0x20 mip count, +0x24 face count, +0x28 frame count,
+0x30 flags, +0x38 image data pointer, +0x40 reflectivity (Vector), +0x4C bump scale, +0x58 low-res format,
+0x5C/+0x60 low-res w/h, +0x68 low-res data, +0xA0/+0xB0 resource info array/count.
Use the virtuals, not these offsets.

### Call-site pins

GMod shaderapidx9.dll (observed):
- `TexImageFromVTF` = IShaderAPI vtable 0x7D5C8 **slot 151** (0x21350). Calls `pVTF` +0xA0 Format (20), +0x80 Depth (16),
  +0xE8 IsCubeMap (29); then volume loader 0x2C280 if Depth > 1, else cube loader 0x2BD80 if IsCubeMap (and a
  hardware-config check), else 2D loader 0x2C010.
- 2D loader 0x2C010 (LoadTextureFromVTF): +0x80 Depth (16) == 1, +0x70 Width (14), +0x78 Height (15), +0x88 MipCount (17) >= levels,
  +0xA8 FaceCount (21) > cube face; loop `iMip = 0 .. levelCount-1`: +0x100 ComputeMipLevelDimensions (32),
  +0x130 ImageData(frame, face, mip) (38). **No GetMipmapRange call.**
- Cube loader 0x2BD80: same checks, loop mips x 6 faces: +0x100 (32), +0x130 ImageData(frame, face, mip) (38).
- Volume loader 0x2C280: loop mips x slices: +0x100 (32), +0x128 ImageData(frame, 0, mip, 0, 0, z) (37).

GMod materialsystem.dll (observed):
- CTexture download loop at 0x40076..0x4009E: per copy `g_pShaderAPI->ModifyTexture(m_pTextureHandles[i])` (+0x4A0, slot 148),
  `g_pShaderAPI->TexImageFromVTF(pVTF, i)` (+0x4B8, slot 151). Frame argument = copy index, as in the reference.
- CTexture header load at 0x3F071..0x3F165: `pVTF` +0x48 Unserialize (9), +0xC8 LowResWidth (25), +0xD0 LowResHeight (26),
  +0xD8 LowResFormat (27), +0x140 LowResImageData (40), +0x40 GetResourceTypes (8). This is the reference
  LoadLowResTexture/resource sequence and pins those slots independently of the shaderapi side.
- CVTFTexture's own ImageData(6) (slot 37) calls through its vtable at +0x98 (19), +0x90 (18), +0x130 (38);
  NormalizeTopMipLevel (54) calls +0x100 (32) and +0x130 (38). Observed.

### Slot numbers of the methods the reference upload uses

| Method | GMod slot | byte offset | same as reference |
|---|---|---|---|
| Width | 14 | 0x70 | yes |
| Height | 15 | 0x78 | yes |
| Depth | 16 | 0x80 | yes |
| MipCount | 17 | 0x88 | yes |
| RowSizeInBytes | 18 | 0x90 | yes |
| FaceSizeInBytes | 19 | 0x98 | yes |
| Format | 20 | 0xA0 | yes |
| FaceCount | 21 | 0xA8 | yes |
| FrameCount | 22 | 0xB0 | yes |
| Flags | 23 | 0xB8 | yes |
| IsCubeMap | 29 | 0xE8 | yes |
| ComputeMipLevelDimensions | 32 | 0x100 | yes |
| ImageData(frame, face, mip, x, y, z) | 37 | 0x128 | yes |
| ImageData(frame, face, mip) | 38 | 0x130 | yes |
| ImageData() | 39 | 0x138 | yes |
| GetMipmapRange | **absent** | - | ref 55 |

Because slots 0-53 are identical, a call through the sdk2013 `IVTFTexture` header is correct for every method
except `UnserializeEx` and `GetMipmapRange`. The safest header change is to `#ifdef` those two out of our copy
(or never call them).

---

## 2. CPixelWriter

Reference (MSVC x64, `/d1reportSingleClassLayoutCPixelWriter`), size 48:

| Off | Field | Type |
|---|---|---|
| 0x00 | m_pBase | uchar* |
| 0x08 | m_pBits | uchar* |
| 0x10 | m_BytesPerRow | ushort |
| 0x12 | m_Size | uchar |
| 0x13 | m_nFlags | uchar (1 = float, 2 = 16-bit float, 4 = swap nibbles) |
| 0x14 | m_RShift | short |
| 0x16 | m_GShift | short |
| 0x18 | m_BShift | short |
| 0x1A | m_AShift | short |
| 0x1C | m_RMask | uint |
| 0x20 | m_GMask | uint |
| 0x24 | m_BMask | uint |
| 0x28 | m_AMask | uint |
| 0x2C | padding | 4 bytes |

**GMod uses exactly this layout.** Observed on both sides:

- GMod shaderapidx9 `TexLock` (IShaderAPI slot 152, 0x214E0) forwards the writer to the lock helper 0x2C520
  (LockTexture + inlined SetPixelMemory). After `LockRect` it stores `[w+0]` = `[w+8]` = pBits (qword),
  `word [w+10h]` = Pitch, `byte [w+13h]` = 0, then a per-format switch writes `byte [w+12h]` (size), shifts as words
  at +0x14/+0x16/+0x18/+0x1A and masks as dwords at +0x1C..+0x28. Examples: RGBA32323232F writes
  `dword [w+12h]=0x110` (size 16, flags 1), `dword [w+16h]=0x00400020` (G 32, B 64), `word [w+1Ah]=0x60`, masks -1;
  RGBA16161616F writes size 8 flags 3, shifts 0/16/32/48, masks 0xFFFF; BGRA8888-style writes shifts 0x10/0x08/0x00/0x18
  and masks 0xFF. All consistent with reference `SetPixelMemory`.
- GMod materialsystem lightmap upload (0x2ED4E and 0x2EE89, CMatLightmaps): `g_pShaderAPI->TexLock(0, 0, x, y, w, h, writer)`
  through +0x4C0 (**slot 152**), `TexUnlock` +0x4C8 (**slot 153**); the writer is a member at `this+0x68`.
  The inlined writer code in 0x2DB90 reads `[this+68h]` m_pBase, `[this+70h]` m_pBits (qword, also written by Seek),
  `word [this+78h]` m_BytesPerRow, `byte [this+7Ah]` m_Size, `byte [this+7Bh]` m_nFlags (tests bits 1 and 2),
  `word [this+7Ch]` / `[this+7Eh]` R/G shift (signed). Seek = `pBase + y*BytesPerRow + x*Size`. Matches the reference.

Conclusion: fill the writer with the reference inline `SetPixelMemory(format, pMem, stride)` from the sdk2013
header; no GMod-specific changes. m_BytesPerRow is 16-bit, so a locked region's row pitch must be below 65536 bytes
(same limit as the reference). Observed.

---

## 3. ShaderAPITextureHandle_t

- 64-bit value (`intp`): materialsystem loads handles as qwords from its handle arrays (`[m_pTextureHandles + i*8]`,
  `[rbx+38h] + i*8`) and passes them in rdx. Observed.
- GMod shaderapidx9 uses it as **a pointer**, same as the reference `CUtlFixedLinkedList<Texture_t>` (whose index type
  is the element address in `CUtlFixedMemory`): the modify-texture handle at CShaderAPIDx8 +0x2D48 is dereferenced
  directly; validity is `!(elem->m_Previous == elem && elem->m_Next != elem)` with links at **+0x70/+0x78**, so the
  list element is `Texture_t` (0x70 bytes) + prev + next. 0 = invalid (`INVALID_SHADERAPI_TEXTURE_HANDLE`). Observed.
- materialsystem appears to treat the value as opaque (stores, compares, passes back). Inferred: not every
  materialsystem use was audited, so our replacement can return either a pointer or an index as long as it is
  non-zero, unique while live, and 64-bit clean; a pointer-sized value is the conservative choice.

---

## 4. Unresolved / not checked

- engine.dll's CVTFTexture vtable has the same entry counts (55/54) but its bodies were not compared slot by slot.
- Slot bodies 1, 41-51 were matched by position and the absence of any shift, not by individual body analysis.
- materialsystem uses of texture handles other than ModifyTexture/TexImageFromVTF/TexLock were not audited for
  arithmetic on the handle value.
