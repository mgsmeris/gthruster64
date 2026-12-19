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
VertexLitGeneric: the flashlight pass of materials with a cubemap, self-illum or a flashlight-incompatible feature
(these materials draw the flashlight without them in the stock engine; ours does the same for the bump and skin programs), depth blend, seamless mapping, `selfillum_envmapmask_alpha`,
envmap sphere legacy, cloak, sheen, emissive blend, distance alpha, compressed vertex normals (the renderer decompresses), morph targets; all stock shaders without a class (a 16 bit integer HDR sky texture,
UnlitTwoTexture, SubRect, ...). The list of what round 6 ported and did not port is below.

Parameters that GMod's `stdshader_dx9.dll` has and the SDK does not (section 2.6), or SDK ones that were missed: a material that
changes one falls back. VertexLitGeneric / UnlitGeneric (all three programs): `$linearwrite`, `$vertexalphatest`, `$ambientonly`,
`$treesway`, `$envmaplightscale`, `$notint`, `$allowdiffusemodulation 0`, `$phongdisablehalflambert`, `$phongalbedoboost` other than 1,
`$envmapfresnelminmaxexp`, `$fleshinteriorenabled`. LightmappedGeneric / WorldVertexTransition: `$envmaplightscale`, `$addbumpmaps`,
`$pointsamplemagfilter`. Water: `$flowmap`, `$lightmapwaterfog`, `$forceenvmap`, `$waterblendfactor` other than 1. Refract:
`$localrefract`. SpriteCard: `$orientation` 3 and 4, `$aimatcamera`.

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
Ported in round 6 (all in `gthruster64/native/shaders`; every port has cases in `test/g64shaderstest.cpp`; the pack is now 1864 shaders, 1497 unique,
15.5 MB, up from 1450 / 1116 / 11.0 MB; the wrinkle axis alone added about 2.8 MB, the water, refract and eye programs the rest):

- Water (`Program::Water`, `Program::WaterCheap`, `shader_water.cpp`): the pass with reflection and refraction (`water_ps2x.fxc`) and the cheap pass
  (`WaterCheap_ps2x.fxc`), scrolling normal maps, fog tint, fresnel, reflection and refraction. 16 cases, bit identical except the unblended cheap pass against the 8 bit normalisation cube (worst 3, tolerance 6, assuming a
  32x32 per face signed 8 bit cube). Not ported: HDR integer reflection (x4), ATI2N normal compression, `$translucent` beyond sorting, reflection only without a
  base texture and without refraction (falls back), `r_waterforceexpensive`. The water tint alpha is taken as 1. `FrameConstants` gained `time` (see below).
- Refract (`Program::Refract`, `shader_refract.cpp`): normal map warp, blur, masked pass (blend `InverseAlpha`), secondary normal map, tint texture,
  cubemap, silhouette fade, vertex colour modulate, models and skinning. 15 cases, bit identical. Not ported (fall back): compressed normal maps, `$alphatest`,
  masked with blur. The stock tangent-space eye vector mixed with the world normal is ported as it is. The renderer supplies the default secondary normal map,
  environment map and tint texture (white, flat normal, black cube) when the material has none, and the frame buffer copy as `StandardTexture::FrameBuffer`.
- Eyes and EyeRefract (`Program::Eyes`, `Program::EyeRefract`, `shader_eyes.cpp`, `shader_eye_refract.cpp`): planar iris and glint projections with vertex
  lighting (Eyes); sphere ray cast, parallax iris, cornea normal, pupil dilation, ambient occlusion, environment reflection (EyeRefract). 4 and 6 cases, bit
  identical. Not ported (fall back): `$intro`, flashlight, cloak, light warp, emissive blend, the flex stream. The glint damping that the stock code computes on the CPU
  (`GetAmbientLightCubeLuminance`) is computed in the vertex shader from the ambient cube as the mean over the six faces of the dot product with
  (0.3, 0.59, 0.11): an assumption, the stock function is not in the SDK. The stock Eyes shader ignores the baked static light colour, so does ours. EyeRefract
  writes no alpha (assumed stock default). `vortwarp_vs20_helper.h` is missing from the SDK; the test replaces it by the shared vertex code (`INTRO` is 0).
- Sky_HDR_DX9 (`Program::SkyHdrCompressed`, in `shader_sky.cpp`): the compressed HDR texture (method A, rgbs) with the hand filtered exposure scale, and the
  plain HDR texture through the sky program. 4 cases, bit identical. Method B (`hdrcompressedtexture0`) is not ported: the stock pixel shader for it is a
  debug shader that writes solid red. `ParamValue` gained the texture size.
- Wrinkle and stretch maps of the skin program (`WRINKLEMAP` axis): base and normal, with the flex wrinkle weight as a vertex attribute. 3 cases, bit identical.
  The weight comes from the new vertex attribute `VertexWrinkle` (a float at TEXCOORD3: the stock flex stream's w times the model's wrinkle flex scale); the stock
  morph deltas of the same stream are not ported. The VMT parameters are `$compress`, `$stretch`, `$bumpcompress`, `$bumpstretch`.
- The flashlight pass of the bump and skin programs: `PrepareFlashlight` of VertexLitGeneric now accepts normal-mapped and phong materials and returns the
  bump or skin program with a `FLASHLIGHT` combo. The flashlight alone lights the surface (no lights, no ambient cube, no environment map, no self-illumination,
  no light warp, no rim light), added to the target, as the stock helper does. `flashlight_ps2x.fxc` is not in the SDK, but for these two shaders the stock pixel shaders
  carry the flashlight code themselves (`vertexlit_and_unlit_generic_bump_ps2x.fxc` and `skin_ps20b.fxc` with `FLASHLIGHT=1`, stock `DoFlashlight` and
  `DoSpecularFlashlight`), so the references are the stock shaders and the 8 cases (`bump_flashlight*`, `skin_flashlight*`) are bit identical: plain, shadows with no
  lambert and skinning, translucent with detail and fog, alpha test with an ignored environment map; skin plain, shadows with no lambert and skinning, fast path
  translucent with fog, phong warp with detail and an exponent map. The skin pass adds the flashlight's phong highlight (masked by the diffuse flashlight term,
  fresnel ranges and boost as stock). The stock skin shader takes the noise texel from the position divided by the linear depth (`vProjPos.xy / vProjPos.z`) and
  ours does the same; the bump shader divides by w. The skin program's wrinkle textures moved to slots 4, 5, 6 and 11 so that slots 10, 12 and 15 stay the
  flashlight's. Round 4's flashlight rules (section 2.5) apply unchanged.
- DecalModulate (`Program::DecalModulate`, `shader_decal_modulate.cpp`): `$basetexture`, `$frame`, `$color`, `$alpha`, `$vertexcolor`. The SDK has no source for it
  (it is one of the shaders that exist only in the DLL, section 1), so this is our reading of how the engine draws it, not a port: the gamma-space sprite shaders'
  arithmetic (texture read without sRGB conversion, times the raw vertex colour, times the raw constant colour) without the light scale, blend `Modulate2x`
  (destination colour times source colour, twice) into the target's non-sRGB view (`PassState.gammaTarget`), fog toward grey 0.5 (`FogMode::Grey`, `drawState.w` 2),
  no depth write, the decal depth bias, no alpha write, no culling. Gamma space is required, not a guess: the modulate texel 0.5 (128) must leave the target as it
  is, and twice destination times source only does that when neither side is linearised (an sRGB read and blend turn 128 into 0.43 and darken the whole decal
  quad). The stock DLL draws it with `vertexlit_and_unlit_generic_vs20` (with the `TREESWAY` combo) and `decalmodulate_ps20b` (2 static x 2 dynamic combos), so the
  stock pixel shader has one static combo more than ours (probably vertex alpha, not verified). The 4 cases (`decal_modulate_*`) compare against the gamma-space
  stock sprite shaders with those states; they prove the arithmetic and the state we chose, not that GMod's DLL does the same. Check the result in game against
  a stock decal (blood, scorches) before trusting it; if it differs, only `shader_decal_modulate.cpp` and its HLSL change.

Not started or not finished in round 6: UnlitTwoTexture, SubRect, the 16 bit integer HDR sky, morph targets, and the ones listed under not ported above.

Still the fallback after round 6: UnlitTwoTexture, SubRect, Sky_HDR_DX9 method B, the rest of the unported lists above, and every shader that has no class.

What g64render must follow after round 6 (ABI changes, `abi/g64_abi.h` and `g64shaders.h`):

1. `FrameConstants.time` (+16 bytes, the struct is 208 bytes): the water's scroll clock.
2. New programs: Water = 10, WaterCheap = 11, Refract = 12, Eyes = 13, EyeRefract = 14, SkyHdrCompressed = 15, DecalModulate = 16, each with its material
   struct and `G64_*_TEXTURE_*` slots (`WaterMaterial`, `WaterCheapMaterial`, `RefractMaterial`, `EyesMaterial`, `EyeRefractMaterial`,
   `SkyHdrCompressedMaterial`, `DecalModulateMaterial`), and the vertex formats the `PreparedPass.vertexAttributes` ask for: Refract Position, Normal, TexCoord0,
   TangentS, TangentT (optional Color, Bones); Eyes and EyeRefract Position, TexCoord0 (Bones when skinned); Water Position, Normal, TexCoord0, TangentS,
   TangentT, with TexCoord1 and TexCoord2 when `$basetexture` is set; DecalModulate Position, TexCoord0 and Color when `$vertexcolor`.
3. `BlendMode::InverseAlpha` (D3D12 source `INV_SRC_ALPHA`, destination `SRC_ALPHA`) and `BlendMode::Modulate2x` (source `DEST_COLOR`, destination `SRC_COLOR`;
   the alpha channel takes `DEST_ALPHA` and `SRC_ALPHA`, because Direct3D 12 has no colour factors for alpha).
4. `FogMode::Grey` and `ObjectConstants.drawState.w` 2: fog toward (0.5, 0.5, 0.5).
5. `PassState.decalDepthBias`: the decal polygon offset (the stock `SHADER_POLYOFFSET_DECAL`). The test has no depth buffer, so nothing checks it; the renderer
   picks the depth bias values.
6. `StandardTexture::FrameBuffer`: the frame buffer copy that Refract and Water sample. `ParamValue.textureWidth` and `textureHeight`: the texture sizes the
   renderer fills in for the compressed HDR sky.
7. Skin program: wrinkle texture slots 4, 5, 6 and 11 (`G64_SKIN_TEXTURE_WRINKLE`, `_STRETCH`, `_NORMALWRINKLE`, `_NORMALSTRETCH`) and the vertex attribute
   `VertexWrinkle` (`1u << 12`): a float at TEXCOORD3.
8. `PrepareFlashlight` now returns passes of the bump and skin programs: nothing new in the root signature, but `PlanDraw` of those passes needs the draw's
   `DrawVariant` (skinned) as for the first pass. The flashlight pass of the skin program binds its textures at the same fixed slots (t10, t12, t15).
9. `PassState.gammaTarget` (added in the review of round 6): draw the pass into the colour target's non-sRGB view, so the shader's output and the blend stay
   in gamma space, as sa12 does for `D3DRS_SRGBWRITEENABLE` 0. Only DecalModulate sets it. A renderer that ignores it draws every modulate decal too dark.
   sa12 does not consume `PreparedPass` yet (nothing in `sa12/` includes `g64shaders.h`; it draws the stock shaders' snapshots), so there is nothing to honour until the
   renderer takes passes. Where it goes then: `Renderer::Draw` picks the colour view in `draw.h` (`srgbTarget = s.srgbWrite && st.rt->rtvSrgb.ptr`, the pipeline's
   `rtf[0]` and the `OMSetRenderTargets` view); a pass with `gammaTarget` is a snapshot with `srgbWrite` 0, which takes the target's `rtv` / `rtvFormat` (the linear
   view) and leaves the blend in gamma space. `decalDepthBias` is `Snapshot::polyOffset = SHADER_POLYOFFSET_DECAL`, which `Renderer::PolygonOffset` turns into the
   bias of the buffer's depth convention (reversed, `gfx_reversed_z`, included).
10. The skin program lost its `PHONG_USE_EXPONENT_FACTOR` axis (GMod's DLL has neither `$phongexponentfactor` nor that combo, section 2.6), so its combo keys
   changed; the renderer takes them from `Prepare` as before. `$tintreplacesbasecolor` was a name the stock DLL does not have: the parameter is
   `$blendtintcoloroverbase`, and only VertexLitGeneric reads it.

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

### 2.6 Checked against GMod's stock `stdshader_dx9.dll` (review of round 6)

The parameter tables of the stock DLL are static `ShaderParamInfo_t` arrays in `.data` (name, help, type, default, flags; 48 bytes
each), read with `pefile` from `bin/win64/stdshader_dx9.dll`; the combo counts come from the headers of the stock `.vcs` files in
`garrysmod/garrysmod_dir.vpk` (`shaders/fxc/*.vcs`, version 6: total and dynamic combo counts). The SDK counts come from the
`// STATIC:` and `// DYNAMIC:` lines of the `.fxc` files for ps20b / vs20.

- Every parameter name of our tables exists in the stock table of its shader, or is a material flag or a base shader parameter, except
  the ones corrected: `$tintreplacesbasecolor` (stock: `$blendtintcoloroverbase`, VertexLitGeneric only) and `$phongexponentfactor` (not in
  GMod). VertexLitGeneric has no `$hdrcolorscale` and no `$gammacolorread` (UnlitGeneric has both), WorldVertexTransition no `$alpha2` and
  no `$alphatestreference`, WorldTwoTextureBlend no `$alphatestreference`: ours now ignores those where the stock shader does. Eyes has
  no `$cloakpassenabled`; ours only falls back when a material sets it, which costs nothing in look.
- GMod additions (the fallback list of section 2.3): VertexLitGeneric `$phongalbedoboost`, `$phongdisablehalflambert`,
  `$envmapfresnelminmaxexp` [0 1 2], `$notint`, `$allowdiffusemodulation` 1, `$envmaplightscale`, `$treesway` and its 15 companions (also
  UnlitGeneric); LightmappedGeneric `$envmaplightscale`, `$addbumpmaps`, `$pointsamplemagfilter`, `$phong` with `$phongexponent2` and the
  key-light phong set (not examined); Water the CS:GO flow map set, `$lightmapwaterfog`, `$forceenvmap`, `$waterblendfactor`; Refract
  `$localrefract`, `$localrefractdepth`; SpriteCard `$aimatcamera`, `$orientationmatrix`, `$useinstancing`.
- Combo counts, stock against SDK (static x dynamic): equal for lightmappedgeneric_ps20b / vs20, vertexlit_and_unlit_generic_ps20b,
  sprite, spritecard_ps20b, refract, eyes, eye_refract, sky, sky_hdr_compressed_rgbs, worldtwotextureblend. Different:
  skin_ps20b 86016 x 80 against 43008 x 160 (GMod adds the static `PHONG_HALFLAMBERT`, set from `$phongdisablehalflambert` and on
  by default: the disassembly of the combo setup reads one parameter's integer as `value == 0` when it is defined and takes 1 otherwise,
  the parameter index being inferred to be that one, and drops the dynamic `PHONG_USE_EXPONENT_FACTOR`);
  vertexlit_and_unlit_generic_bump_ps20b 43008 static against 21504 (one more static axis, probably `CUBEMAP_SPHERE_LEGACY`, whose
  `$envmapsphere` already falls back); vertexlit_and_unlit_generic_vs20 1536 static against 512 (`TREESWAY` 0..2); spritecard_vs20
  5 dynamic against 3 (orientations 0..4); water_ps20b 3072 static against 128, water_vs20 32 against 4, watercheap_ps20b 384 against 96.
- Not checked and still assumed: what the extra water and cheap water combos do when their parameters are not set (they could change
  the default water look; nothing in the parameter defaults says so), and whether GMod's skin shader computes the envmap fresnel
  from `$envmapfresnelminmaxexp` (materials that set it fall back).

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
phong (`skin_*`, 17 cases: exponent constant and map, boost and tint, albedo tint map, fresnel ranges, phong warp,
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
Round 6 added (all bit identical except the water note above): water (`water_*`, 16 cases), refract (15), eyes (4) and eye refract (6), HDR sky (`skyhdr_*`, 4),
skin wrinkle (`skin_wrinkle_*`, 3), the flashlight of the bump and skin programs (`bump_flashlight*` and `skin_flashlight*`, 8), DecalModulate (`decal_modulate_*`, 4, against our
reading, section 2.3). The run had 213 cases, all passing; the review of round 6 removed `skin_phong_exponent_factor` (212 cases) and changed the
references of `vertexlit_hdr_envmap` and `bump_fog_depth_hdr` (VertexLitGeneric ignores `$hdrcolorscale`) and of `decal_modulate_*` (gamma space). That
build and run is still to be done; the pack sizes quoted above predate it (the skin pixel shaders halve).
A deliberate 10% error in one reference constant was caught by 5 cases in round 1, so the comparison is sensitive.
The lightmap offset of the test quad is large enough that the three bumped lightmap samples differ.
