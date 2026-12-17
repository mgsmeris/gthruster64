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

Ported now: LightmappedGeneric, WorldVertexTransition, VertexLitGeneric (with normal maps and phong), UnlitGeneric, Sprite (items 1 and 2).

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

Unported features (fall back): blend modulate, seamless mapping, outline and soft edges, masked blending, the
lightmapped flashlight pass with a second normal map, self-shadowed bump, envmap or light warp, rare lightmapped mixes the pack leaves out (second normal map with a detail texture, light
warp with detail / second normal map / second base texture, self-shadowed bump without diffuse bump lighting); for
VertexLitGeneric: the flashlight pass of normal-mapped (`bump`) and phong (`skin`) materials, and of materials with a cubemap, self-illum or a flashlight-incompatible feature, wrinkle and stretch maps, depth blend, seamless mapping, `selfillum_envmapmask_alpha`,
envmap sphere legacy, cloak, sheen, emissive blend, distance alpha, compressed vertex normals (the renderer decompresses); all stock shaders without a class (Sky_HDR_DX9 and the compressed HDR sky, a 16 bit integer HDR sky texture,
SpriteCard, Water, Eyes, Refract, DecalModulate, WorldTwoTextureBlend, UnlitTwoTexture, SubRect, ...).

Ported in round 2: LightmappedGeneric / WorldVertexTransition normal maps (diffuse bump over three lightmaps, self-shadowed
bump, second normal map blended by vertex alpha, bump mask, normal map alpha as envmap mask, `$basetexturenoenvmap`,
`$basetexture2noenvmap`, `$bumptransform`, `$bumptransform2`, light warp, `$ssbump` detail modes 10 and 11, `$albedo`
replacing `$basetexture`, envmap reflecting the bumped normal); fog, depth and water-fog alpha, HDR, skinning, dynamic
and static vertex lights for all ported shaders, with test cases (round 1 had written them without testing).

Ported in round 3: VertexLitGeneric normal maps and light warp (`vertexlit_and_unlit_generic_bump`: pixel lighting with up to four
lights and the ambient cube, half lambert, light warp, self-illum with fresnel, normal map alpha as envmap mask, detail blend modes
0 to 6, blend tint, alpha test, skinning, fog and depth alpha); phong and rim light (`skin_vs20` / `skin_ps20b`: exponent
constant, map and factor, phong warp, fresnel ranges, boost, constant and albedo tint, base alpha and inverted phong mask,
diffuse warp, envmap with fresnel, self-illum with fresnel, detail, rim light with exponent, boost and mask). Everything
below is still the fallback.

Ported in round 4:

- The combo pack shrank from 18.4 MB (2297 shaders, 1826 unique) to 10.5 MB (1384 shaders, 1057 unique, including the new
  programs below): `HALFLAMBERT`, `BLENDTINTBYBASEALPHA` and `ALPHATEST` are material constants in the four material
  programs (`MaterialCommon.alphaParams` z and w, and the blend-tint float of each material), read with a runtime branch.
  All cases stayed bit identical. Cost to know about: every draw of those programs now runs a shader that contains
  `clip`, so a GPU may disable early depth rejection for opaque draws. If measurement shows that, the alpha test axis
  can be restored per program (one axis and one `combo.Set` each).
- The flashlight pass, section 2.5: VertexLitGeneric / UnlitGeneric's flashlight (lit, no cubemap, no self-illum,
  no normal map, no phong) through `PrepareFlashlight`, and LightmappedGeneric / WorldVertexTransition (plain, normal map,
  second base texture, detail) through the `WorldFlashlight` program.
- Sky (`Program::Sky`): `$color`, `$basetexturetransform`, depth alpha, no fog, sRGB read unless `textureFloat`. The four
  texel-offset coordinates of the stock vertex shader are zero and never read, so the port has one.

Ported in round 5:

- SpriteCard (`Program::SpriteCard`, `shader_spritecard.cpp`): the shader of every particle system. Orientations 0 to 2, frame blend, maximum luminance
  frame pick, `$extractgreenalpha`, dual sequences with the three blend modes and the zoom, `$ramptexture`, `$addbasetexture2`, `$addself`,
  `$addoverblend`, soft particles (`$depthblend`, reading the frame buffer's destination alpha as `StandardTexture::FrameBufferDepth`), size and
  distance fades. Not ported: `$splinetype` (splinecard_vs20.fxc is not in the SDK, so those materials fall back). The renderer must submit the card
  vertex format (`VertexParticleCard`, `VertexParticleSecondSequence`: the stock TEXCOORD0 to 7 sizes) and, new in `FrameConstants`, the view's world-space
  axes (`viewAxes`, which the stock shader gets as the model-view matrix) and the viewport transform. `$depthblend` defaults to 1; the renderer sets it to
  0 when soft particles are off (`-softparticlesdefaultoff`, `mat_reduceparticles`). Assumption not checked against the DLL: the depth feathering constant
  is `$depthblendscale` in x only on PC (`SetDepthFeatheringPixelShaderConstant` is not in the SDK). Blend mode `PremultipliedAlpha` (one, 1 - source alpha) is new.
  The stock MAXLUMFRAMEBLEND2 combo is taken from `$maxlumframeblend1`, as the stock C++ does.
- WorldTwoTextureBlend (`Program::WorldTwoTexture`, `shader_world_two_texture.cpp`): detail blended over the base by the detail alpha (or the detail alpha
  mask mode), normal map with diffuse bump lighting, self-illumination, vertex colour, `$albedo`. It ignores `$color`, as the stock one does. Not ported (fallback):
  seamless mapping, the flashlight, a material with no `$detail` (the stock shader uses a default texture of its own), a normal map without the detail alpha mask
  or with vertex colour (the stock pixel shader skips those combos).
- Water, Refract, Eyes and EyeRefract, DecalModulate, Sky_HDR_DX9, wrinkle and stretch maps, and the flashlight of the bump and skin programs were not started;
  they stay on the fallback. DecalModulate has no `.fxc` in the SDK (section 1), so a port could only be tested against our own reading of it. The SDK's water
  shader has no flow map (`water.cpp` has `$scroll1` and `$scroll2` only), so there is no flow to port.

Still the fallback after round 5: Sky_HDR_DX9 and the compressed HDR sky, UnlitTwoTexture, Water, Eyes and
EyeRefract, Refract, DecalModulate, SubRect, the flashlight of the bump and skin programs, and wrinkle
and stretch maps of the skin program. (Round 4 list, of which SpriteCard and WorldTwoTextureBlend are now ported:)

Still the fallback after round 4: Sky_HDR_DX9 and the compressed HDR sky, SpriteCard, UnlitTwoTexture, Water, Eyes and
EyeRefract, Refract, DecalModulate, WorldTwoTextureBlend, SubRect, the flashlight of the bump and skin programs, and wrinkle
and stretch maps of the skin program. The round ended before these were started.

### 2.5 What g64render must submit for the flashlight pass

A flashlight pass is a second draw of a material that the flashlight reaches. The stock engine does the same
(`hasFlashlight` in `DrawPass`).

1. For each material and each flashlight that touches the draw, call `IShader::PrepareFlashlight(params, config, out)`.
   `false` means the material has no ported flashlight pass: draw the stock shader's flashlight pass through the
   fallback. On success `out.passes[0]` is drawn after the normal passes of the material, with the usual root
   parameters 0 to 6 and the pass's constants and textures. `PreparedPass.flashlight` is `true`.
2. Root parameter 7 is `CBV(b5)`, a `FlashlightConstants` (`abi/g64_abi.h`). Fill it per flashlight, once per frame:
   - `worldToTexture`: row-major, the transpose of the stock `VMatrix` that `SetFlashlightVertexShaderConstants`
     uploads with `.Base()` (register k holds output component k, so row i of ours is component i of those registers).
   - `color`: the flashlight colour times `0.25` in HDR or `2.0` without, times `2.5` if blending is sRGB-correct
     (`SetFlashLightColorFromState`); `w` is `2.0` for `$flashlightnolambert` materials, else `0`.
   - `position`, `attenuation` (constant, linear, quadratic, `w` the far plane).
   - `shadowTweaks`: x the filter size (vertex-lit: `filterSize / shadowMapResolution`; the world pass uses
     `filterSize / 1024`, as the stock world code does), y the shadow attenuation (times `0.1` for sRGB-correct blending),
     zw the jitter of `HashShadow2DJitter`.
   - `screenScale`: back buffer size divided by 32 (the size of the rotation noise map); `state.x` is 1 when the
     flashlight has shadows.
3. Texture slots outside the material's own: `t15` the flashlight cookie (sRGB read), `t10` the 32x32 rotation noise
   (non-sRGB, point), `t12` the shadow depth map (a plain depth shader resource, `r` is the depth, point sampler `s12`,
   no comparison sampler). The shader does the compare itself, with the stock ATI path (8 taps rotated by the noise map),
   which is what the test reproduces bit for bit with `FLASHLIGHTDEPTHFILTERMODE=1`. Bind a 1x1 white depth when
   the flashlight has no shadows (`state.x` is 0, the slot is not read).
4. The pass state comes ready from `PrepareFlashlight`: additive blend (alpha-add when `$alpha` is not 1 or the base
   texture is translucent), no depth write, no alpha write, fog to black, depth func EQUAL when the material is alpha
   tested (`PassState.depthEqual`, with the alpha test off in the shader of those passes).
5. Vertex-lit: the pass uses the same program as the first pass with the `FLASHLIGHT` combo, so `PlanDraw`
   needs the same `DrawVariant` (skinned or not); it ignores dynamic and static lights.

Standard texture `StandardTexture::Grey` is the stock `TEXTURE_GREY` that a flashlight pass of a material without a base
texture binds.

### 2.4 Assumptions to verify with an sa12 trace

`BaseShader.cpp` (shaderlib) is not in the SDK. Used from memory and NOT yet checked against `stdshader_dx9.dll`
(it has no symbols, so finding `DefaultFog`, `SetDefaultBlendingShadowState` and the state setup by REA needs a trace
of a running game, which this round did not do): default state (depth nearer-or-equal, depth writes on, alpha function
GEQUAL 0.7, cull on), blend types (BT_BLEND src alpha / inv src alpha, BT_BLENDADD src alpha / one, BT_ADD one / one,
alpha channel blended with the colour factors), translucent materials do not write depth, additive materials fade fog
to black (`DefaultFog`), and `SetPixelShaderConstantGammaToLinear` / `ModulationToLinear` for the sprite colour and HDR
scale. The test cannot check these because it compares shader output, not state.

Added in round 3, same kind of assumption: a directional light's position in the pixel lighting is `lightingOrigin - direction *
10000` (taken from the sa12 `CommitPixelShaderLighting`, not from the SDK); the bump shader ignores the static vertex light
like the stock pixel shader does; `tex1D` of the stock ps_2_b reads a scalar into both coordinates, so the light warp is
sampled at (r, r) (real warp textures are one pixel high, so only the first matters). The detail blend mode of the bump and
skin programs is a material constant, not a shader permutation. The shader pack grew from 782 shaders (4.4 MB) to 2297
(1826 unique, 18.4 MB) in round 3; round 4 made `HALFLAMBERT`, `BLENDTINTBYBASEALPHA` and `ALPHATEST` constants (section 2.3).

Added in round 4, same kind of assumption: the additive blend of the flashlight pass (`SetAdditiveBlendingShadowState`:
alpha-add if alpha-modulated or the base texture is translucent, else add), fog to black with no depth or alpha writes, depth
func EQUAL for alpha-tested materials, the colour scale and attenuation factors of section 2.5, and `TEXTURE_GREY`
for materials without a base texture. All taken from memory of `BaseVSShader.cpp`, which the SDK does not have. The pixel
shader of the stock world flashlight (`flashlight_ps2x.fxc`) is not in the SDK either: the reference of the world flashlight cases
is a pixel shader written for the test from the stock vertex shader (`lightmappedgeneric_flashlight_vs20.fxc`) and the stock
`DoFlashlight`, so those cases prove the port against that reading, not against the stock pixel shader. The shadow depth path
is the stock ATI one (manual compare, no hardware filtering); the NVIDIA hardware PCF path is not ported.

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
all cases pass, nearly all bit identical (worst difference 0). Covered: sprite normal / glow / transadd / range and
height fog / HDR (sRGB and gamma) / alpha-add two-pass / frame-blend two-pass (with HDR and fog);
LightmappedGeneric plain / envmap with mask and contrast / fast path / self-illum tint / translucent with vertex colour
and `$alpha2` / alpha test / additive detail / base alpha envmap mask / range fog / height fog with water-fog alpha /
depth alpha / additive with black fog / HDR envmap; normal maps: plain, with envmap, with envmap mask, normal map
alpha mask, `$basetexturenoenvmap`, self-shadowed bump (with envmap, with second map), transforms, detail (additive
and self-shadowed modes 10 and 11), WorldVertexTransition with second normal map and `$basetexture2noenvmap`, bump
mask, light warp (plain and bumped), fog / depth alpha / HDR with bump, bump with self-illum, vertex colour and alpha;
UnlitGeneric / VertexLitGeneric: all of the above environment variants, 1 to 3 dynamic lights (point, spot,
directional) with half lambert, static vertex light, skinning with envmap lit and unlit, detail blend modes 2 to 9;
VertexLitGeneric normal maps (`bump_*`, 26 cases: 0 to 4 lights, half lambert, no ambient, envmap, normal map alpha mask,
self-illum and fresnel, light warp, detail modes 1 to 6, blend tint, alpha test, skinning, fog / depth / HDR / water alpha);
phong (`skin_*`, 18 cases: exponent constant, map and factor, boost and tint, albedo tint map, fresnel ranges, phong warp,
diffuse warp, base alpha and inverted masks, envmap fresnel, rim light with and without mask, self-illum fresnel, detail,
blend tint, no ambient, skinning with fog / depth alpha / HDR, alpha test); flashlight (`flash_generic_*`, 6 cases:
plain, shadows, translucent with no lambert, detail with fog and shadows, skinned with alpha and depth, alpha test ignoring the
envmap; `flash_lmg*` and `flash_wvt*`, 8 cases: plain, translucent with shadows, normal map, normal map with shadows and no
lambert, second base texture with detail, normal map with detail, alpha test, `$alpha`); Sky (`sky_*`, 3 cases: plain, colour with
transform, depth alpha); SpriteCard (`card_*`, 19 cases: plain, additive, add-self, add-over-blend, second texture, colour ramp, soft particles, extract green
alpha, maximum luminance, dual sequence with all blend modes and zoom, orientations 0 to 2, size fade, far fade and maximum size; worst difference 1);
WorldTwoTextureBlend (`wttb_*`, 10 cases: plain, detail alpha mask, normal map with and without diffuse bump lighting, self-illumination, vertex colour with alpha, alpha test,
transforms with fog and depth alpha, additive with height fog, HDR lightmap; bit identical). All bump and skin cases are bit identical except
two bump cases with a worst difference of 1.
A deliberate 10% error in one reference constant was caught by 5 cases in round 1, so the comparison is sensitive.
The lightmap offset of the test quad is large enough that the three bumped lightmap samples differ.
