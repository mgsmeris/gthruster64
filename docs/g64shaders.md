# g64shaders: our shader DLL

`g64shaders.dll` replaces GMod's `stdshader_dx9.dll`. `g64render` (the Direct3D 12 renderer) calls it
natively. Sources: `gthruster64/native/shaders/`. Build: `build-shaders.cmd [test]`. Test:
`obj\g64shaderstest.exe [--dump dir] [--case name]`.

## 1. Inventory

### What the stock DLL registers

Names come from the strings of `bin/win64/stdshader_dx9.dll`. Re-verified with REA on 2026-12-17
(`open_binary` on the DLL, sha256 9813006f..., then `search_strings`): the registered shader class names and
`lightmapped_4wayblend_*` combo names exist at 0x18009af20-0x18009c268 and the RTTI
`.?AVCShader@Lightmapped_4WayBlend@@` at 0x1800ce9b0. The rest of the list is from a raw scan of the same file
and is not re-verified one by one.

In the SDK sources (`sdk2013/mp/src/materialsystem/stdshaders`, 87 .cpp, 100 .fxc) and in the DLL:
Cable, Cloud, DebugMRTTexture, DebugMorphAccumulator, DebugTextureView, DepthWrite, EyeRefract, EyeGlint, Eyes,
LightmappedGeneric (+DX8/DX6 variants), Refract, Sky, Sprite, Spritecard, Teeth, UnlitGeneric,
VertexLitGeneric, VolumeClouds, Water, WorldTwoTextureBlend, WorldVertexAlpha, WorldVertexTransition and
the screen-space shaders.

In the DLL and not in the SDK (GMod and newer Source 2013 additions, no source here): Aftershock,
BufferClearObeyStencil, Cloak, ColorCorrection, Core, DecalBaseTimesLightmapAlphaBlendSelfIllum,
DecalModulate, Downsample_nohdr, Engine_Post, FilmDust, FilmGrain, Ghostrobo, HDRSelectRange,
IntroScreenSpaceEffect, JellyFish, Lightmapped_4WayBlend, LightmappedReflective, Modulate, MonitorScreen,
MorphAccumulate, MorphWeight, MotionBlur, Occlusion, ParticleLitGeneric, ParticleSphere, Portal,
PortalRefract, PortalStaticOverlay, Sample4x4(+_Blend), Shadow, ShadowBuild, ShadowModel, ShatteredGlass,
SolidEnergy, TreeLeaf, UnlitTwoTexture, VortWarp, WindowImposter, Wireframe, WriteStencil, WriteZ.
For these the SDK sources cannot tell what GMod changed; only the DLL's `.vcs` bytecode is the truth, so they
are not ported but served through the fallback (section 3.3).

`game_shader_generic_garrysmod.dll` (not replaced) adds the `g_*` shaders and `gmodscreenspace`.

### Usage in the game's materials

`tools/vmtusage.py` reads every VPK (read-only) and the loose `garrysmod/materials`:
12066 .vmt files, base game content only (addons not counted).

| shader | vmts | | shader | vmts |
|---|---|---|---|---|
| LightmappedGeneric | 4495 | | Eyes | 70 |
| VertexLitGeneric | 3692 | | EyeBall | 66 |
| UnlitGeneric | 2102 | | DecalModulate | 61 |
| Sprite | 256 | | Refract | 54 |
| WorldVertexTransition | 247 | | WorldTwoTextureBlend | 50 |
| Sky | 247 | | Wireframe | 38 |
| SpriteCard | 120 | | Cable | 33 |
| UnlitTwoTexture | 110 | | Teeth | 29 |
| SubRect | 106 | | ScreenSpace_General | 28 |
| Water | 81 | | Modulate | 24 |

The tail has 1 to 8 materials per shader (post-processing, debug, VortWarp, Cloud, ...).

### Priority

1. LightmappedGeneric, VertexLitGeneric, UnlitGeneric (together 84% of materials).
2. Sprite, WorldVertexTransition.
3. Sky, SpriteCard, UnlitTwoTexture, SubRect.
4. Water, Eyes/EyeRefract, DecalModulate, Refract, WorldTwoTextureBlend.
5. Wireframe, Cable, Teeth, Modulate, the rest.

Ported now: LightmappedGeneric, WorldVertexTransition, VertexLitGeneric, UnlitGeneric, Sprite (items 1 and 2).

## 2. Design

### 2.1 Who calls whom

- `g64render` -> `g64shaders.dll`: native C++ interface in `g64shaders.h`. No Valve layout here. The
  DLL has one export, `G64CreateShaderLibrary`. A material's variables go in as `MaterialParams` (a table per
  shader with the stock names and defaults); `IShader::Prepare` returns the passes: program, combo key, fixed
  function state, one constant buffer image, texture slots, vertex attributes. `PlanDraw` adds the per-draw
  choices (skinning, vertex lighting, dynamic lights). `IShaderLibrary::Bytecode(program, stage, combo)` returns DXIL.
- Binding model (`abi/g64_abi.h`, shared by C++ and HLSL): b0 frame, b1 object, b2 material, b3 lighting,
  b4 bones as root CBVs; t0-15 and s0-15 as two descriptor tables (one sampler per texture slot, like Source's
  per-texture state). One root signature for every shader, stored in the pack.
- Combos: static combos are DXC `-D` defines, one pipeline per (program, combo). The stock dynamic combos
  are data: fog type, depth-to-alpha, water-fog-to-alpha and the stock fast paths are resolved by `Prepare` into
  constants (the fast-path constants are what the general path computes with default settings, so there is one
  pixel path). Skinning, dynamic light and static vertex light stay vertex-shader combos chosen by `PlanDraw`.
  Alpha test is a `clip()` combo (D3D12 has none).
- Combo tables (`ComboAxis`: define, bits, stage mask) live in the shader .cpp files and are the single source of truth:
  `tools/listcombos.cpp` prints every valid (program, stage, combo) from them, `tools/buildshaders.py` compiles them
  in parallel with DXC (SM 6.0), dedupes identical bytecode (782 shaders, 551 unique, 4.4 MB) and writes a pack
  that `rc.exe` embeds as resource `G64PACK`. A combo key is masked by the bits the stage reads, so the vertex shader
  count does not multiply with pixel-only axes. Invalid combos follow the stock SKIP lines.
- Conventions kept from Source because the data arrives that way: row vectors, row-major matrices. Shading is linear
  into an sRGB target; there is no D3D9 half-pixel offset. Sprites with `$nosrgb 1` (the default) shade in gamma
  space in the stock engine and write to a non-sRGB target; ours converts gamma to the linear value that the sRGB
  target converts back, so the stored bytes are equal (blending of such sprites happens in linear instead of gamma
  space, the only visible difference, and only for blended sprites in that mode).

### 2.2 Serving the stock ShaderDLL interface

Only `game_shader_generic_garrysmod.dll` still needs it: the engine asks each shader DLL for
`CreateInterface("ShaderDLL004")` (`IShaderDLL`, 6 slots) and that DLL talks to `ShaderSystem002`. Since
`g64render` replaces the material system, `g64render` exports both (it is the binary that dll links to) and
`g64shaders` is not involved in it: those shaders keep their D3D9 `.vcs` bytecode, which `g64render` runs through
the existing sm3hlsl translation. `ShaderEntryLock` is not needed for our shaders because they hold no engine state.

### 2.3 Fallback for a stock shader not ported

`Prepare` returns false for any material that uses an unported feature (listed below) or any shader without a class.
`g64render` then draws that material through the stock shader's `.vcs` bytecode and the translation path
(`sm3hlsl.h`, already verified against D3D9 by `shadereq`), with constants and state from the stock shader
setup. Nothing is lost relative to today; each port moves a shader from the fallback to the native path.

Unported features (fall back): bump maps, ssbump, bump masks, light warp, blend modulate, seamless mapping,
outline and soft edges, distance alpha, flashlight pass, phong, rim light, depth blend, self-illum fresnel,
envmap sphere legacy, cloak, sheen, emissive blend, compressed vertex normals (the renderer decompresses),
the DETAIL_BLEND_MODEs the stock lightmapped shader itself skips.

### 2.4 Assumptions to verify with an sa12 trace

`BaseShader.cpp` (shaderlib) is not in the SDK. Used from memory: default state (depth nearer-or-equal, depth
writes on, alpha function GEQUAL 0.7, cull on), blend types (BT_BLEND src alpha / inv src alpha, BT_BLENDADD src alpha / one,
BT_ADD one / one), translucent materials do not write depth. The test cannot check these because it compares
shader output, not state. The sprite constant colour handling (gamma to linear when SRGB) is from `sprite_dx9.cpp`.

## 3. Test

`test/g64shaderstest.cpp` draws every case twice on the WARP adapter into a 64x64 target and compares in 8 bit:

- ours: `Prepare` -> `PlanDraw` -> DXIL from the pack -> our root signature;
- reference: the SDK `.fxc` sources compiled by `D3DCompile` (vs_2_0, ps_2_b, the combos the stock C++ would pick),
  translated by `sm3hlsl.h` to SM5, run with constants written out from the stock helper code
  (`lightmappedgeneric_dx9_helper.cpp`, `vertexlitgeneric_dx9_helper.cpp`, `sprite_dx9.cpp`) for the same VMT values.

Why this reference: it is the stock shader math itself (not a re-implementation in the test), it is the path the sa12
backend runs the game's shaders on, and that path is verified against a real D3D9 device by `shadereq`. A CPU
evaluation of the .fxc would be a second translator to trust; D3D9 bytecode through sa12 is exactly this path. Limits:
the stock C++ side is reproduced by hand in the test (constants, combos), so a wrong reading of the stock helper would be
in both; the fixed-function state (depth, culling) is not compared.

A case passes with at most 0.2% of the samples differing by more than 3 and none by more than 8. Result of the last run:
17 of 17 cases pass, with a worst difference of 0 (bit identical) in all of them: sprite normal / glow / transadd,
LightmappedGeneric plain / envmap with mask and contrast / envmap fast path / self-illum tint / translucent with vertex
colour and `$alpha2` / alpha test / additive detail / base alpha envmap mask, WorldVertexTransition with base2 and detail
and texture transform, UnlitGeneric vertex colour / alpha test, VertexLitGeneric translucent / envmap + mask + detail +
contrast / self-illum with half lambert. A deliberate 10% error in one reference constant was caught by 5 cases, so the
comparison is sensitive.

Not covered by the test: skinning, dynamic lights, fog, depth/water-fog alpha, HDR, the sprite
frame-blend and alpha-add two-pass modes, DETAIL_BLEND_MODE above 1 for generic.
