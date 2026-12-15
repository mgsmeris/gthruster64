# GMod x64 shaderapidx9: dynamic-state layouts vs Source SDK 2013

Binaries (GMod x64, bin\win64 unless noted):
- shaderapidx9.dll sha256 81d05be4dba509ad9686a279b59509326ab9efb837792961b75d8557bbcef373
- engine.dll sha256 f65f5e99a05677b83fa80ded5e6426614ab158f66b5f6a04875467e93df52a1d
- garrysmod\bin\win64\client.dll sha256 405619a25797b2b79c88d707b90b71e92f8974889b7ab5b2aa1129db250dff66

Labels: **O** = observed in disassembly/decompilation, **I** = inferred.

The IShaderAPI vtable of CShaderAPIDx8 is at 0x18007d5c8 (second of three `CShaderAPIDx8::vftable`s; the first,
0x18007d478, 42 slots, is the CShaderDeviceDx8 base at object offset 0). The IShaderAPI sub-object sits at
CShaderAPIDx8+0x380 (O: SetSamplerBorderAddressing does `lea rbx,[rcx-0x380]` to reach the device base and call its
slot 35). **All member offsets below are relative to the IShaderAPI `this` (full object + 0x380).**
Slot alignment was checked against layout.txt: ExecuteCommandBuffer (94) calls 45/46/48/98/155 exactly where the
reference calls SetPixelShaderFogParams / SetVertexShaderStateAmbientLightCube / CommitPixelShaderLighting /
SetDepthFeatheringPixelShaderConstant / BindTexture.

| Slot | Method | Implementation |
|---|---|---|
| 44 | GetLight | 0x180017f90 |
| 51 | GetFlashlightState | 0x180017e80 |
| 61-66 | Set/Get Float/Int/Vector RenderingParameter | 0x18001e560, 0x18001e960, 0x1800204a0, 0x180017f10, 0x180017f70, 0x180018440 |
| 77 | GetFlashlightStateEx | 0x180017eb0 |
| 79 | GetDX9LightState | 0x180017c90 |
| 94 | ExecuteCommandBuffer | 0x180015a60 |
| 99 | SetSamplerBorderAddressing (GMod) | 0x180016ef0 |
| 127 | SetLight | 0x18001eb10 |
| 188 | OcclusionQuery_GetNumPixelsRendered | 0x180019690 |
| 210 | SetFlashlightStateEx | 0x18001e2a0 |
| 254 | OverrideTextureFilter (GMod) | 0x180016e90 |
| 255 | OverrideBlend (GMod) | 0x180019cb0 |
| 256 | OverrideBlendAlpha (GMod) | 0x180019d80 |
| 257 | GetFogMaxDensity (GMod) | 0x180017f60 |

## 1. ExecuteCommandBuffer command set

Command stream is a packed int32 stream; pointers/handles are 8 bytes and **unaligned** (at +4).

| Cmd | Value | Payload after the int cmd | Total bytes | Same as ref? |
|---|---|---|---|---|
| CBCMD_END | 0 | - | 4 | yes (O); GMod has a 128-entry return stack that is never pushed, so END always returns |
| CBCMD_JUMP | 1 | uint8* target (8, at +4) | - | yes (O) |
| CBCMD_JSR | 2 | uint8* sub (8, at +4); recursive call via own slot 94 | 12 | yes (O) |
| SET_PIXEL_SHADER_FLOAT_CONST | 256 | int first, int n, float[n*4] | 12+16n | yes (O) |
| SET_VERTEX_SHADER_FLOAT_CONST | 257 | int first, int n, float[n*4] | 12+16n | layout yes (O); behaviour differs, see below |
| SET_VERTEX_SHADER_FLOAT_CONST_REF | 258 | not handled (falls through as a no-op) | - | ref also does not handle it |
| SETPIXELSHADERFOGPARAMS | 259 | int reg | 8 | yes (O) -> slot 45 |
| STORE_EYE_POS_IN_PSCONST | 260 | int reg | 8 | yes (O), source this+0xbb4 |
| COMMITPIXELSHADERLIGHTING | 261 | int reg | 8 | yes (O) -> slot 48 |
| SETPIXELSHADERSTATEAMBIENTLIGHTCUBE | 262 | int reg (6 regs from this+0x1288) | 8 | yes (O) |
| SETAMBIENTCUBEDYNAMICSTATEVERTEXSHADER | 263 | - | 4 | yes (O) -> slot 46 |
| SET_DEPTH_FEATHERING_CONST | 264 | int reg, float scale | 12 | yes (O) -> slot 98 |
| BIND_STANDARD_TEXTURE | 512 | int sampler, int StandardTextureId | 12 | yes (O); handle table at this+0x3ac0 (8-byte entries), 0 -> ShaderUtil()->BindStandardTexture (vtbl+0x48) |
| BIND_SHADERAPI_TEXTURE_HANDLE | 513 | int sampler, ShaderAPITextureHandle_t (8) | 16 | yes (O) -> slot 155 |
| SET_PSHINDEX | 1024 | int idx | 8 | yes (O); inlined write to ShaderManager+0xc |
| SET_VSHINDEX | 1025 | int idx | 8 | yes (O); inlined write to ShaderManager+0x8 |
| 2000-2003 (mainline flashlight/uberlight/nearz) | - | not handled | - | ref does not handle them either |
| **GMod extra** | **2004 (0x7d4)** | int sampler, int mode | 12 | **GMod-only** (O) |

GMod differences inside the known commands (O):
- 256/257/260/262: before calling the D3D device, GMod compares the payload against the cached constants
  (FUN_180010a80 trims unchanged leading/trailing registers; 260/262 compare against this+0xbb4 / this+0x1288)
  and only uploads the changed sub-range via IDirect3DDevice9::SetPixelShaderConstantF (vtbl+0x368) /
  SetVertexShaderConstantF (vtbl+0x2f0), then memcpy's to both cached copies (VS: arrays pointed to by this+0x1488 and
  this+0x2460; PS: arrays pointed to by this+0x14a0 and this+0x2478; 16 bytes per register). Ref calls Set*ShaderConstantInternal(..., false).
- 257: if `HardwareConfig+0x4f8 < 90` and first_reg > 46, first_reg -= 10 (I: register remap for parts with
  fewer VS constants).

Command 2004 (O, sampler state cache stride 0x28 at this+0x15f8: +8 ADDRESSU, +0xc ADDRESSV, +0x10 ADDRESSW,
+0x14 MAGFILTER, +0x18 MINFILTER, +0x1c MIPFILTER):
- mode 1: MIN, MAG and MIP filter = D3DTEXF_POINT (1), via SetSamplerState(sampler, 6/5/7, 1) with redundancy check.
- mode 2: MAGFILTER = POINT only.
- any other mode: no change.

## 2. LightDesc_t

**sizeof = 0x58 (88), identical to reference.** (O: SetLight copies 5x16+8 bytes into this+0x1124 + i*0x58;
GetLight returns `this + 0x1124 + i*0x58`, no bounds check.)

| Off | Field | Used by SetLight (O) |
|---|---|---|
| 0x00 | LightType_t m_Type | 0 disable, 1 point -> D3DLIGHT_POINT, 2 directional -> D3DLIGHT_DIRECTIONAL(3), 3 spot -> D3DLIGHT_SPOT(2) |
| 0x04 | Vector m_Color | diffuse rgb (a=1.0) |
| 0x10 | Vector m_Position | |
| 0x1c | Vector m_Direction | |
| 0x28 | float m_Range | D3D Range (directional uses 0x5368d4a5) |
| 0x2c | float m_Falloff | |
| 0x30..0x38 | m_Attenuation0/1/2 | |
| 0x3c | float m_Theta | clamped to Phi-0.001 |
| 0x40 | float m_Phi | clamped to pi |
| 0x44 | m_ThetaDot | copied only |
| 0x48 | m_PhiDot | copied only |
| 0x4c | uint m_Flags | copied only |
| 0x50 | OneOver_ThetaDot_Minus_PhiDot | copied only |
| 0x54 | m_RangeSquared | copied only |

SetLight bounds: `0 <= i < HardwareConfig+0x54c` (MaxNumLights). D3DLIGHT9 shadow array at this+0xf84 (stride 0x68),
enabled flags at this+0x1284[i], dirty bytes at this+0x12e8/0x12ec. Studiorender/materialsystem call sites were
**not** separately disassembled; the 88-byte size is established from shaderapidx9 (and matches the ref header on x64).

## 3. LightState_t (GetDX9LightState)

sizeof 8 (int + 3 bools + pad), same size as ref. **Byte 5/6 semantics differ from the sdk2013 header.**

| Off | GMod writes (O) | sdk2013 field name | sdk2013 value |
|---|---|---|---|
| 0x0 | m_DynamicState.m_NumLights (this+0x130c) | m_nNumLights | same |
| 0x4 | ambient cube (this+0x1288, 6 x Vector4D) any non-zero | m_bAmbientLight | same |
| 0x5 | m_pRenderMesh->HasColorMesh() (mesh vtbl+0xe8 = CMeshBase slot 29) | m_bStaticLightTexel | ref writes false |
| 0x6 | 0 | m_bStaticLightVertex | ref writes HasColorMesh() |

I: GMod's header orders the bools {m_bAmbientLight, m_bStaticLightVertex, m_bStaticLightTexel} (the later-branch
order). Binary contract: byte 5 = "has static vertex lighting (color mesh)", byte 6 = always 0.

## 4. FlashlightState_t

**GMod sizeof = 0x98 (152); reference x64 = 0x88 (136); +16 bytes.** Identical up to and including
m_nShadowQuality (0x70). Field-by-field copies in shaderapidx9 SetFlashlightStateEx (0x18001e2a0) and engine
CShadowMgr::UpdateFlashlightState (0x180151930) agree exactly (O).

| Off | GMod | Ref off | Notes |
|---|---|---|---|
| 0x00 | Vector m_vecLightOrigin | 0x00 | |
| 0x0c | Quaternion m_quatOrientation | 0x0c | |
| 0x1c | m_NearZ | 0x1c | client ProjectedTexture:SetNearZ writes obj+0x24 = state+0x1c (O) |
| 0x20 | m_FarZ | 0x20 | |
| 0x24 | m_fHorizontalFOVDegrees | 0x24 | |
| 0x28 | m_fVerticalFOVDegrees | 0x28 | |
| 0x2c/0x30/0x34 | Quadratic/Linear/Constant atten | same | |
| 0x38 | float m_Color[4] | 0x38 | |
| 0x48 | ITexture* m_pSpotlightTexture | 0x48 | |
| 0x50 | int m_nSpotlightTextureFrame | 0x50 | |
| 0x54 | bool m_bEnableShadows | 0x54 | |
| 0x55 | bool m_bDrawShadowFrustum | 0x55 | |
| 0x58..0x6c | ShadowMapResolution, FilterSize, SlopeScaleDepthBias, DepthBias, JitterSeed, Atten | same | |
| 0x70 | int m_nShadowQuality | 0x70 | |
| **0x74** | **float ortho left** (GMod) | - | client SetOrthographic writes -abs(arg) (O; name I) |
| **0x78** | **float ortho top** (GMod) | - | -abs(arg) |
| **0x7c** | **float ortho right** (GMod) | - | abs(arg) |
| **0x80** | **float ortho bottom** (GMod) | - | abs(arg) |
| **0x84** | **bool m_bOrtho** (GMod) | - | SetOrthographic arg 1 (O) |
| **0x85** | **bool no-cull** (GMod) | - | ProjectedTexture:SetNoCull writes it (O) |
| **0x86** | **bool skip shadow updates** (GMod) | - | ProjectedTexture:SetSkipShadowUpdates writes it (O) |
| 0x87 | bool m_bScissor | 0x74 | I: the only remaining bool, directly before the 4 ints |
| 0x88 | int m_nLeft | 0x78 | |
| 0x8c | int m_nTop | 0x7c | |
| 0x90 | int m_nRight | 0x80 | |
| 0x94 | int m_nBottom | 0x84 | |

Client offsets: the Lua ProjectedTexture object holds the state at +8 (O: SetNearZ -> obj+0x24; SetOrthographic
0x18010a2a0 -> obj+0x7c..0x8c; SetNoCull 0x18010a230 -> obj+0x8d; SetSkipShadowUpdates 0x18010a6e0 -> obj+0x8e).
GMod's engine has no `r_flashlightscissor` string (the ref scissor cvar is gone), so 0x87 is not confirmed by a use.

Get/Set behaviour (O), same as ref:
- SetFlashlightStateEx(state, worldToTexture, depthTex): FlushBufferedPrimitives (slot 115), copy state to this+0x48,
  VMatrix to this+0xe0 (64 bytes), depth texture to this+0x120; if HardwareConfig vtbl+0x1c0 (I: SupportsPixelShaders_2_b)
  is false, clears m_bEnableShadows (this+0x9c) and the depth texture.
- GetFlashlightState(VMatrix&): copies this+0xe0 to the out matrix, returns `this+0x48`.
- GetFlashlightStateEx(VMatrix&, ITexture**): as above plus `*pp = *(this+0x120)`.

## 5. Rendering parameters

| Array | GMod storage | GMod bound (O) | Ref |
|---|---|---|---|
| int | this+0x3930, 20 x int | `0 <= i < 20` | MAX_INT_RENDER_PARMS = 20 |
| float | this+0x3980, 20 x float | `0 <= i < 20` | MAX_FLOAT_RENDER_PARMS = 20 |
| vector | this+0x39d0, 20 x Vector (12) | `0 <= i < 20` | MAX_VECTOR_RENDER_PARMS = 20 |

Out-of-range: Set ignores; GetInt/GetFloat return 0; GetVector returns (0,0,0). Same sizes as reference. (Enum
member values were not observable from these functions.)

## 6. GMod-only methods

**SetSamplerBorderAddressing(Sampler_t s)** (slot 99, 0x180016ef0) (O): unless the device is deactivated
(device-base slot 35, I: IsDeactivated), SetSamplerState(s, D3DSAMP_ADDRESSU/V/W (1/2/3), D3DTADDRESS_BORDER (4));
then caches U/V/W = 4 in the sampler cache (this+0x1600/0x1604/0x1608 + s*0x28). Border colour is not set.

**OverrideTextureFilter(bool bMin, int filter)** (slot 254, 0x180016e90) (O): bMin true -> this+0x3bf0, false ->
this+0x3bf4; FlushBufferedPrimitives (slot 115) if the value changes. Consumed only in the texture-bind commit
(0x18001ff00): if this+0x3bf0 != 0 it replaces MINFILTER; if this+0x3bf4 != 0 it replaces MAGFILTER, and also
MIPFILTER when the texture has >1 mip level. Value is a raw D3DTEXTUREFILTERTYPE / TEXFILTER (0 none = no override,
1 point, 2 linear, 3 anisotropic). (I: first arg = "is min filter".)

**OverrideBlend(bool bOverride, bool bBlendEnable, ShaderBlendFactor_t src, ShaderBlendFactor_t dst, ShaderBlendOp_t op)**
(slot 255, 0x180019cb0 -> 0x18002f2c0 on the transition table at this+0x3080) (O):
- Returns early if a global's vtbl+0x118 is true (I: device deactivated).
- Factors mapped by 0x180020de0: ZERO 0->1, ONE 1->2, DST_COLOR 2->9, ONE_MINUS_DST_COLOR 3->10, SRC_ALPHA 4->5,
  ONE_MINUS_SRC_ALPHA 5->6, DST_ALPHA 6->7, ONE_MINUS_DST_ALPHA 7->8, SRC_ALPHA_SATURATE 8->11, SRC_COLOR 9->3,
  ONE_MINUS_SRC_COLOR 10->4 (standard D3DBLEND). Op: ADD 0->1, SUBTRACT 1->2, REVSUBTRACT 2->3, MIN 3->4, MAX 4->5;
  anything else -> ADD.
- bOverride true: stores flag (tt+0x548), enable (tt+0x54a), src/dst/op (tt+0x54c/0x550/0x554); sets
  D3DRS_ALPHABLENDENABLE (27) = bBlendEnable and, if enabled, SRCBLEND (19), DESTBLEND (20), BLENDOP (171).
- bOverride false: clears the flag and re-applies the current shadow state's blend enable/src/dst/op.

**OverrideBlendAlpha(...)** (slot 256, 0x180019d80 -> 0x18002f4d0): same arguments and mapping, for
D3DRS_SEPARATEALPHABLENDENABLE (206), SRCBLENDALPHA (207), DESTBLENDALPHA (208), BLENDOPALPHA (209); state at
tt+0x549/0x558/0x55c/0x560/0x564.

**float GetFogMaxDensity()** (slot 257, 0x180017f60): returns this+0x1344 (m_DynamicState.m_FogMaxDensity, written by
FogMaxDensity at 0x180016780, which also refreshes the PS fog constants).

## 7. OcclusionQuery_GetNumPixelsRendered (0x180019690)

Identical to reference (O). The handle is the IDirect3DQuery9* itself; calls GetData(&n, 4, bFlush) (vtbl+0x38, flags
= bool so 1 = D3DGETDATA_FLUSH).
- hr == D3DERR_DEVICELOST (0x88760868) or D3DERR_NOTAVAILABLE (0x8876086A) -> returns -2 (OCCLUSION_QUERY_RESULT_ERROR)
- hr == S_FALSE -> returns -1 (OCCLUSION_QUERY_RESULT_PENDING)
- else returns n, with negative values clamped to 0 (ref: `nPixels & 0x80000000 -> 0`).

## Evidence snippets

ExecuteCommandBuffer 2004:
```
else if (iVar4 == 0x7d4) { iVar4 = p[1]; mode = p[2]; p += 3;
  mag = *(this+s*0x28+0x160c); mip = *(this+s*0x28+0x1614);
  if (mode == 1) { mag=1; mip=1; min=1; ... SetSamplerState(s,6,..) }
  else { ... if (mode != 2) goto keep; mag = 1; }
  ... SetSamplerState(s,5,mag); SetSamplerState(s,7,mip);
```
GetDX9LightState:
```
*(byte*)(state+4) = ambientNonZero;
*state = *(int*)(this+0x130c);
*(byte*)(state+5) = m_pRenderMesh->vtbl[0xe8/8]();   // HasColorMesh
*(byte*)(state+6) = 0;
```
SetFlashlightStateEx tail (GMod-only part):
```
this+0xbc..0xc8 <- state+0x74..0x80 (4 dwords)
this+0xcc..0xcf <- state+0x84..0x87 (4 bytes)
this+0xd0..0xdc <- state+0x88..0x94 (4 dwords)
copy VMatrix -> this+0xe0; this+0x120 = depthTex
```
Client ProjectedTexture:SetOrthographic (0x18010a2a0):
```
obj[0x8c] = bool(arg2);
if (obj[0x8c]) { obj+0x7c = -|arg3|; obj+0x80 = -|arg4|; obj+0x84 = |arg5|; obj+0x88 = |arg6|; }
```
OcclusionQuery_GetNumPixelsRendered:
```
hr = q->GetData(&n, 4, bFlush);
if (((hr + 0x7789f798) & ~2) == 0) return -2;
if (hr == 1) return -1;
return n < 0 ? 0 : n;
```
