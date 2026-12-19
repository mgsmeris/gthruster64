// Constant buffer layouts and binding slots shared by the C++ side of g64shaders and its HLSL.
// The same file is included by both languages, so a layout cannot drift between them.
//
// Binding model (the root signature is G64_ROOT_SIGNATURE in g64_common.hlsli):
//   b0 FrameConstants      once per view
//   b1 ObjectConstants     once per draw (the renderer's per-object upload)
//   b2 <shader>Material    once per material, built by the shader's Prepare()
//   b3 LightingConstants   vertex-lit shaders only
//   b4 BoneConstants       skinned draws only
//   b5 FlashlightConstants flashlight passes only (a fourth root parameter after the two tables)
//   t0..t15 / s0..s15      one descriptor table each; the slot of every texture is named below
//
// Conventions kept from Source because the data arrives that way, not because a binary needs
// them: row vectors (mul(float4(p, 1), M)), matrices stored row-major, Direct3D clip space.
#ifndef G64_ABI_H
#define G64_ABI_H

#ifdef __cplusplus
#include <cstdint>
#define G64_ROW_MAJOR
#define G64_STATIC_ASSERT_SIZE(type, bytes) static_assert(sizeof(type) == (bytes), #type " layout")
namespace g64
{
struct float4 { float x, y, z, w; };
struct uint4 { uint32_t x, y, z, w; };
struct float4x4 { float4 row[4]; };
#else
#define G64_ROW_MAJOR row_major
#define G64_STATIC_ASSERT_SIZE(type, bytes)
#endif

#define G64_MAX_BONES 53      // Source's limit; a bone is a 4x3 matrix
#define G64_MAX_LIGHTS 4
#define G64_TEXTURE_SLOTS 16

// Values of ObjectConstants.drawState.x: which pixel fog the draw uses.
#define G64_FOG_RANGE 0   // distance fog, or none when the frame's fog parameters say so
#define G64_FOG_HEIGHT 1  // fog below the water plane

struct FrameConstants
{
    G64_ROW_MAJOR float4x4 viewProj;
    float4 eyePosWaterZ;         // xyz camera position, w water plane height
    float4 fogParams;            // x end / range, y water plane height, z maximum density, w 1 / range
    float4 fogColor;             // rgb linear fog colour, w 1 / destination alpha depth range
    float4 lightScale;           // x linear, y lightmap, z environment map, w gamma light scale
    float4 viewAxes[3];          // xyz: the world-space direction of the view's x (right), y (up) and z axes; screen-aligned particles expand along them
    float4 viewport;             // xy: viewport size / back buffer size, zw: viewport origin / back buffer size (the stock ViewportTransformScaled)
    float4 time;                 // x the current time in seconds (the stock CurrentTime): the water scrolls its normal maps with it
};
G64_STATIC_ASSERT_SIZE(FrameConstants, 128 + 64 + 16);

struct ObjectConstants
{
    G64_ROW_MAJOR float4x4 world;   // model to world; the fourth row is the translation
    float4 entityColor;             // render colour and alpha of the entity
    uint4 drawState;                // x fog type (G64_FOG_*), y write depth to alpha, z write water fog to alpha,
                                    // w which colour fog fades toward: 0 the frame's fog colour, 1 black (additive
                                    // passes), 2 grey 0.5 (modulating passes)
};
G64_STATIC_ASSERT_SIZE(ObjectConstants, 96);

struct LightInfo
{
    float4 color;        // rgb colour, w 1 for a directional light
    float4 dir;          // xyz direction, w 1 for a spot light
    float4 pos;
    float4 spotParams;   // x exponent, y stop angle cosine 1, z cosine 2, w 1 / (cosine1 - cosine2)
    float4 atten;        // constant, linear, quadratic
};

struct LightingConstants
{
    float4 ambientCube[6];          // +x -x +y -y +z -z
    LightInfo lights[G64_MAX_LIGHTS];
    uint4 lightState;               // x number of dynamic lights, y 1 when the pixel shaders add the ambient cube
    float4 lightingOrigin;          // xyz where the model was lit from: directional lights sit far from it for the pixel shaders
};
G64_STATIC_ASSERT_SIZE(LightingConstants, 96 + 4 * 80 + 32);

// The flashlight of a flashlight pass. Every field is the value that the stock shaders read from the
// register named in its comment; docs/g64shaders.md section 2.5 says how g64render fills it.
struct FlashlightConstants
{
    G64_ROW_MAJOR float4x4 worldToTexture;   // world space to the flashlight's texture space (xy cookie, z depth)
    float4 color;           // rgb flashlight colour times the stock scale, w 2 when $flashlightnolambert is set (c28)
    float4 position;        // xyz flashlight origin
    float4 attenuation;     // constant, linear and quadratic attenuation, w far plane distance
    float4 shadowTweaks;    // x filter size / shadow map size, y shadow attenuation, zw jitter offset into the noise map
    float4 screenScale;     // xy back buffer size / 32: the noise map repeats every 32 pixels (c31)
    uint4 state;            // x 1 when the shadow depth map is bound and shadows are on
};
G64_STATIC_ASSERT_SIZE(FlashlightConstants, 64 + 6 * 16);

// Texture slots of a flashlight pass. The programs' own textures keep their slots; these three are free
// in every program.
#define G64_FLASHLIGHT_TEXTURE_NOISE 10        // the tiled random rotation map of the shadow filter
#define G64_FLASHLIGHT_TEXTURE_SHADOW_DEPTH 12 // r = depth of the flashlight's depth pass, sampled with a point filter
#define G64_FLASHLIGHT_TEXTURE_COOKIE 15       // the spotlight texture, read as sRGB

struct BoneConstants
{
    float4 bones[G64_MAX_BONES * 3];   // three rows of a 4x3 matrix per bone
};
G64_STATIC_ASSERT_SIZE(BoneConstants, G64_MAX_BONES * 48);

// Per-material constants. Each begins with MaterialCommon.
struct MaterialCommon
{
    float4 tint;         // rgb $color, w $alpha
    float4 alphaParams;  // x alpha test reference (the pixel is dropped below it when w is 1), y the alpha
                         // the lightmapped shaders multiply in a second time, z 1 for half lambert
                         // lighting (the vertex-lit shaders), w 1 when the alpha test runs
};

// ---- Sprite ----
#define G64_SPRITE_TEXTURE_BASE 0

struct SpriteMaterial
{
    MaterialCommon common;
    float4 hdrColorScale;   // x $hdrcolorscale
};
G64_STATIC_ASSERT_SIZE(SpriteMaterial, 48);

// ---- DecalModulate ----
#define G64_DECAL_MODULATE_TEXTURE_BASE 0

struct DecalModulateMaterial
{
    MaterialCommon common;  // rgb $color in linear space
};
G64_STATIC_ASSERT_SIZE(DecalModulateMaterial, 32);

// ---- SpriteCard (every particle system) ----
#define G64_SPRITECARD_TEXTURE_BASE 0
#define G64_SPRITECARD_TEXTURE_RAMP 1
#define G64_SPRITECARD_TEXTURE_DEPTH 2   // the frame buffer's destination alpha depth, read for soft particles

struct SpriteCardMaterial
{
    MaterialCommon common;          // alphaParams x and w: the alpha test
    float4 weights;                 // x $addbasetexture2, y $overbrightfactor, z $addself, w 1 to blend between animation frames
    float4 sizeLimits;              // x $minsize, y $maxsize, z $startfadesize, w $endfadesize (fractions of the distance to the eye)
    float4 distanceFade;            // x where the far fade starts, y 1 / its interval, z $depthblendscale
    float4 zoom;                    // x 0.5 (1 + 1 / $zoomanimateseq2), y 1 / $zoomanimateseq2
    float4 luminanceBlend;          // x pick the brighter frame of the first sequence, y of the second
};
G64_STATIC_ASSERT_SIZE(SpriteCardMaterial, 16 * 7);

// ---- WorldTwoTextureBlend ----
#define G64_WORLDTWO_TEXTURE_BASE 0
#define G64_WORLDTWO_TEXTURE_LIGHTMAP 1
#define G64_WORLDTWO_TEXTURE_DETAIL 2
#define G64_WORLDTWO_TEXTURE_BUMPMAP 3

struct WorldTwoTextureMaterial
{
    MaterialCommon common;          // tint.a is $alpha (this shader ignores $color); alphaParams x and w: the alpha test
    float4 selfIllumTint;           // rgb, linear
    float4 baseTransform[2];
    float4 detailTransform[2];      // the base transform scaled by $detailscale; the normal map follows it
};
G64_STATIC_ASSERT_SIZE(WorldTwoTextureMaterial, 16 * 7);

// ---- Sky ----
#define G64_SKY_TEXTURE_BASE 0

struct SkyMaterial
{
    float4 color;           // rgb $color (times 16 for 16 bit integer HDR textures, which this renderer has none of)
    float4 baseTransform[2];
};
G64_STATIC_ASSERT_SIZE(SkyMaterial, 48);

// Sky_HDR_DX9 with a compressed texture (method A): the same texture slot as the sky
struct SkyHdrCompressedMaterial
{
    float4 inputScale;      // rgb $color times 8
    float4 baseTransform[2];
    float4 textureSizeInfo; // xy the texel offset 0.5 / size - 0.01 / max(width, height), zw the texture's width and height
};
G64_STATIC_ASSERT_SIZE(SkyHdrCompressedMaterial, 16 * 4);

// ---- Water: the pass with reflection and refraction (water_ps2x.fxc) ----
#define G64_WATER_TEXTURE_REFRACT 0     // the refraction render target; its alpha is the scene depth
#define G64_WATER_TEXTURE_BASE 1
#define G64_WATER_TEXTURE_REFLECT 2
#define G64_WATER_TEXTURE_LIGHTMAP 3
#define G64_WATER_TEXTURE_NORMALMAP 4

struct WaterMaterial
{
    float4 refractTint;       // rgb linear
    float4 reflectTint;       // rgb linear
    float4 fogColor;          // rgb linear
    float4 scales;            // x $reflectamount, y $refractamount, z $fogstart, w $fogend - $fogstart
    float4 bumpTransform[2];
    float4 scroll;            // xy $scroll1, zw $scroll2 (units per second)
};
G64_STATIC_ASSERT_SIZE(WaterMaterial, 16 * 7);

// ---- Water: the cheap pass, an environment map blended over the surface (watercheap_ps2x.fxc) ----
#define G64_WATERCHEAP_TEXTURE_ENVMAP 0   // cube
#define G64_WATERCHEAP_TEXTURE_NORMALMAP 1
#define G64_WATERCHEAP_TEXTURE_REFRACT 2

struct WaterCheapMaterial
{
    float4 fogColor;          // rgb as the material gives it (gamma); the shader converts it when it works in HDR
    float4 distanceFade;      // x $cheapwaterstartdistance, y 1 / (end - start), z start / (end - start)
    float4 reflectTint;       // rgb $reflecttint as given, w $reflectblendfactor
    float4 scroll;            // xy $scroll1, zw $scroll2
};
G64_STATIC_ASSERT_SIZE(WaterCheapMaterial, 16 * 4);

// ---- Eyes ----
#define G64_EYES_TEXTURE_BASE 0
#define G64_EYES_TEXTURE_IRIS 1
#define G64_EYES_TEXTURE_GLINT 2

struct EyesMaterial
{
    float4 eyeOrigin;         // xyz
    float4 eyeUp;             // xyz
    float4 irisU, irisV;      // the planar projections of the iris texture coordinates
    float4 glintU, glintV;
    float4 eyeScalars;        // x $dilation (unused by the stock pixel shader), y 1 for $halflambert
};
G64_STATIC_ASSERT_SIZE(EyesMaterial, 16 * 7);

// ---- EyeRefract ----
#define G64_EYEREFRACT_TEXTURE_CORNEA 0
#define G64_EYEREFRACT_TEXTURE_IRIS 1
#define G64_EYEREFRACT_TEXTURE_ENVMAP 2   // cube
#define G64_EYEREFRACT_TEXTURE_AMBIENTOCCLUSION 3

struct EyeRefractMaterial
{
    float4 eyeOrigin;             // xyz
    float4 irisU, irisV;          // the planar projections of the cornea and iris texture coordinates
    float4 ambientOcclusionColor; // rgb $ambientocclcolor
    float4 scalars;               // x $dilation, y $glossiness, w $corneabumpstrength
    float4 eyeball;               // x $eyeballradius, y $parallaxstrength
    float4 eyeScalars;            // x 1 for $halflambert
};
G64_STATIC_ASSERT_SIZE(EyeRefractMaterial, 16 * 7);

// ---- Refract ----
#define G64_REFRACT_TEXTURE_NORMALMAP2 1
#define G64_REFRACT_TEXTURE_SOURCE 2     // the material's $basetexture, or the frame buffer copy
#define G64_REFRACT_TEXTURE_NORMALMAP 3
#define G64_REFRACT_TEXTURE_ENVMAP 4     // cube
#define G64_REFRACT_TEXTURE_TINT 5

struct RefractMaterial
{
    float4 refractTint;       // rgb linear
    float4 envmapTint;        // rgb linear
    float4 controls;          // x $envmapcontrast, y $envmapsaturation, z $refractamount
    float4 bumpTransform[2];
    float4 bumpTransform2[2];
};
G64_STATIC_ASSERT_SIZE(RefractMaterial, 16 * 7);

// ---- LightmappedGeneric and WorldVertexTransition ----
#define G64_LMG_TEXTURE_BASE 0
#define G64_LMG_TEXTURE_LIGHTMAP 1
#define G64_LMG_TEXTURE_ENVMAP 2     // cube
#define G64_LMG_TEXTURE_BASE2 3
#define G64_LMG_TEXTURE_DETAIL 4
#define G64_LMG_TEXTURE_ENVMAPMASK 5
#define G64_LMG_TEXTURE_BUMPMAP 6
#define G64_LMG_TEXTURE_BUMPMAP2 7
#define G64_LMG_TEXTURE_BUMPMASK 8
#define G64_LMG_TEXTURE_LIGHTWARP 9

struct LightmappedMaterial
{
    MaterialCommon common;
    float4 envmapTint;           // rgb
    float4 selfIllumTint;        // rgb
    float4 envmapParams;         // x contrast, y saturation, z fresnel R(0), w 1 - R(0)
    float4 detailTintBlend;      // rgb tint, w blend factor
    float4 baseTransform[2];     // texture coordinate transforms, one row of 2x3 per float4
    float4 detailTransform[2];
    float4 envmapMaskTransform[2];   // the transform of the envmap mask, or of the second normal map of a bump mask
    float4 vertexState;          // x 1 on the vertex shader fast path (no texture transforms)
    float4 bumpTransform[2];     // the transform of the normal map that bump mask and the second normal map use (the base
                                 // transform when a detail texture is set)
    float4 bumpState;            // x $basetexturenoenvmap, y $basetexture2noenvmap
};
G64_STATIC_ASSERT_SIZE(LightmappedMaterial, 16 * 16);

// ---- UnlitGeneric and VertexLitGeneric (one shader, the stock ones share it too) ----
#define G64_GENERIC_TEXTURE_BASE 0
#define G64_GENERIC_TEXTURE_ENVMAP 1       // cube
#define G64_GENERIC_TEXTURE_DETAIL 2
#define G64_GENERIC_TEXTURE_ENVMAPMASK 4
#define G64_GENERIC_TEXTURE_SELFILLUMMASK 11

struct GenericMaterial
{
    MaterialCommon common;
    float4 envmapTintTintReplace;     // rgb envmap tint, w the tint replace factor of $blendtintbybasealpha
    float4 envmapContrast;            // x contrast
    float4 envmapSaturationMask;      // rgb saturation, w how much the self-illumination mask replaces base alpha
    float4 selfIllumTintDetailBlend;  // rgb self-illumination tint, w detail blend factor
    float4 detailTint;                // rgb
    float4 baseTransform[2];
    float4 detailTransform[2];
    float4 vertexAlpha;               // x 1 when the vertex alpha multiplies the result, y 1 for $blendtintbybasealpha
};
G64_STATIC_ASSERT_SIZE(GenericMaterial, 16 * 12);

// ---- VertexLitGeneric with a normal map or a light warp (the stock vertexlit_and_unlit_generic_bump) ----
#define G64_BUMP_TEXTURE_BASE 0
#define G64_BUMP_TEXTURE_ENVMAP 1          // cube
#define G64_BUMP_TEXTURE_DETAIL 2
#define G64_BUMP_TEXTURE_BUMPMAP 3
#define G64_BUMP_TEXTURE_LIGHTWARP 9

struct GenericBumpMaterial
{
    MaterialCommon common;
    float4 envmapTintTintReplace;     // rgb envmap tint, w the tint replace factor of $blendtintbybasealpha
    float4 envmapContrast;            // x contrast, y $detailblendmode, z 1 for $blendtintbybasealpha
    float4 envmapSaturation;          // rgb
    float4 selfIllumTintDetailBlend;  // rgb self-illumination tint, w detail blend factor
    float4 selfIllumFresnel;          // x scale, y bias, z exponent, w brightness
    float4 baseTransform[2];
    float4 detailTransform[2];
};
G64_STATIC_ASSERT_SIZE(GenericBumpMaterial, 16 * 11);

// ---- VertexLitGeneric with phong (the stock skin shader) ----
#define G64_SKIN_TEXTURE_BASE 0
#define G64_SKIN_TEXTURE_SPECWARP 1
#define G64_SKIN_TEXTURE_DIFFUSEWARP 2
#define G64_SKIN_TEXTURE_BUMPMAP 3
#define G64_SKIN_TEXTURE_SPECEXPONENT 7
#define G64_SKIN_TEXTURE_WRINKLE 4         // the compressed base texture (WRINKLEMAP)
#define G64_SKIN_TEXTURE_STRETCH 5        // the stretched base texture
#define G64_SKIN_TEXTURE_NORMALWRINKLE 6  // the compressed normal map
#define G64_SKIN_TEXTURE_NORMALSTRETCH 11  // the stretched normal map
#define G64_SKIN_TEXTURE_ENVMAP 8          // cube
#define G64_SKIN_TEXTURE_DETAIL 13
#define G64_SKIN_TEXTURE_SELFILLUMMASK 14

struct GenericSkinMaterial
{
    MaterialCommon common;
    float4 selfIllumTintDetailBlend;     // rgb self-illumination tint, w detail blend factor
    float4 envmapTintMaskControl;        // rgb envmap tint, w 1 when the normal map alpha is the envmap mask
    float4 selfIllumFresnel;             // x scale, y bias, z exponent, w brightness
    float4 envmapFresnelSelfIllumMask;   // x envmap fresnel, w 1 when a self-illumination mask replaces base alpha
    float4 specularExponent;             // x exponent (negative: read it from the map), or the factor of PHONG_USE_EXPONENT_FACTOR; y $detailblendmode
    float4 fresnelRangesSpecularBoost;   // xyz fresnel ranges encoded as ((mid - min) * 2, mid, (max - mid) * 2), w boost
    float4 specularTintRimExponent;      // xyz specular tint (negative x: tint with the albedo by the map), w rim light exponent
    float4 rimControl;                   // x 1 when the exponent map's alpha masks the rim, y rim boost
    float4 shaderControls;               // x base alpha is the phong mask, y 1 for $blendtintbybasealpha, z tint replacement, w invert phong mask
    float4 baseTransform[2];
    float4 detailTransform[2];
};
G64_STATIC_ASSERT_SIZE(GenericSkinMaterial, 16 * 15);

// ---- the flashlight pass of LightmappedGeneric and WorldVertexTransition ----
#define G64_WORLDFLASH_TEXTURE_BASE 0
#define G64_WORLDFLASH_TEXTURE_DETAIL 2
#define G64_WORLDFLASH_TEXTURE_BASE2 3
#define G64_WORLDFLASH_TEXTURE_BUMPMAP 6

struct WorldFlashlightMaterial
{
    MaterialCommon common;          // tint.a is $alpha
    float4 detailTintBlend;         // rgb detail tint, w blend factor
    float4 baseTransform[2];
    float4 detailTransform[2];      // the base transform scaled by $detailscale
    float4 bumpTransform[2];        // the normal map's transform; unused with a detail texture, which makes the normal map follow the base
};
G64_STATIC_ASSERT_SIZE(WorldFlashlightMaterial, 16 * 9);

#ifdef __cplusplus
}   // namespace g64
#endif
#endif
