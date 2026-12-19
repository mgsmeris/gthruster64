// Refract: port of Refract_vs20.fxc and refract_ps2x.fxc.
//
// Static combos (compile-time defines): BLUR, FADEOUTONSILHOUETTE, CUBEMAP, REFRACTTINTTEXTURE, MASKED, COLORMODULATE,
// SECONDARY_NORMAL (pixel shader), MODEL (vertex shader: a model has its tangent space skinned) and SKINNING.
// The stock normal map compression combo (NORMAL_DECODE_MODE) is not ported: normal maps arrive as plain RGB.
// The eye vector the pixel shader reflects with is in tangent space, as the stock vertex shader leaves it.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"

ConstantBuffer<RefractMaterial> g_material : register(b2);

Texture2D<float4> g_normalMap2 : register(t1);
Texture2D<float4> g_refractSource : register(t2);
Texture2D<float4> g_normalMap : register(t3);
TextureCube<float4> g_envmap : register(t4);
Texture2D<float4> g_refractTintTexture : register(t5);
SamplerState g_normalSampler2 : register(s1);
SamplerState g_refractSampler : register(s2);
SamplerState g_normalSampler : register(s3);
SamplerState g_envmapSampler : register(s4);
SamplerState g_refractTintSampler : register(s5);

// The offsets of the blurred refraction: a fraction of the source target.
static const float BlurFraction = 1.0f / 512.0f;
static const float HalfBlurFraction = 0.5f * BlurFraction;

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
#if COLORMODULATE
    float4 color : COLOR0;
#endif
#if SKINNING
    float4 boneWeights : BLENDWEIGHT;
    uint4 boneIndices : BLENDINDICES;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 bumpUv : TEXCOORD0;            // xy the first normal map, zw the second
    float3 tangentEye : TEXCOORD1;
    float3 worldNormal : TEXCOORD2;
    float3 worldTangent : TEXCOORD3;
    float3 worldBinormal : TEXCOORD4;
    float3 refractXyw : TEXCOORD5;
    float3 viewVector : TEXCOORD6;
    float4 worldPosProjZ : TEXCOORD7;
#if COLORMODULATE
    float4 color : COLOR0;
#endif
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos, worldNormal, worldTangentS, worldTangentT;
#if MODEL
#if SKINNING
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, v.boneWeights, v.boneIndices, worldPos, worldNormal, worldTangentS);
#else
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, 0, 0, worldPos, worldNormal, worldTangentS);
#endif
    // The stock vertex format stores the binormal as the sign of cross(normal, tangent).
    const float binormalSign = dot(cross(v.normal, v.tangentS), v.tangentT) < 0.0f ? -1.0f : 1.0f;
    worldTangentT = cross(worldNormal, worldTangentS) * binormalSign;
#else
    worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    worldTangentS = mul(v.tangentS, (float3x3)g_object.world);
    worldTangentT = mul(v.tangentT, (float3x3)g_object.world);
    worldNormal = mul(v.normal, (float3x3)g_object.world);
#endif

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);

    // Where the projected position lands in the source target (flipped in y).
    float2 refractPos = (float2(projPos.x, -projPos.y) + projPos.w) * 0.5f;
    o.refractXyw = float3(refractPos, projPos.w);

    // The stock vertex shader takes the eye vector from the unskinned position (cModel[0], which is bone 0 of a skinned
    // draw), not from the skinned one.
#if MODEL && SKINNING
    float3 eyeOrigin = float3(dot(float4(v.position, 1), g_bones.bones[0]), dot(float4(v.position, 1), g_bones.bones[1]),
                              dot(float4(v.position, 1), g_bones.bones[2]));
#else
    float3 eyeOrigin = worldPos;
#endif
    float3 worldEye = normalize(g_frame.eyePosWaterZ.xyz - eyeOrigin);
    o.viewVector = -worldEye;
    o.tangentEye = float3(dot(worldEye, worldTangentS), dot(worldEye, worldTangentT), dot(worldEye, worldNormal));

    o.bumpUv.xy = TransformTexCoord(v.baseUv, g_material.bumpTransform);
    o.bumpUv.zw = TransformTexCoord(v.baseUv, g_material.bumpTransform2);

    o.worldNormal = normalize(worldNormal);
    o.worldTangent = worldTangentS;
    o.worldBinormal = worldTangentT;
#if COLORMODULATE
    o.color = v.color;
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);

#if FADEOUTONSILHOUETTE
    float blend = saturate(dot(-i.viewVector, i.worldNormal));
    blend = blend * blend * blend;
#else
    float blend = 1.0f;
#endif

    float4 normal = g_normalMap.Sample(g_normalSampler, i.bumpUv.xy);
    normal.xyz = normal.xyz * 2.0f - 1.0f;
#if SECONDARY_NORMAL
    float3 normal2 = g_normalMap2.Sample(g_normalSampler2, i.bumpUv.zw).xyz * 2.0f - 1.0f;
    normal.xyz = normalize(normal.xyz + normal2);
#endif

#if REFRACTTINTTEXTURE
    float3 refractTint = 2.0f * g_material.refractTint.rgb * g_refractTintTexture.Sample(g_refractTintSampler, i.bumpUv.xy).rgb;
#else
    float3 refractTint = g_material.refractTint.rgb;
#endif
#if COLORMODULATE
    refractTint *= i.color.rgb;
#endif

    float ooW = 1.0f / i.refractXyw.z;
    float2 refractUvNoWarp = i.refractXyw.xy * ooW;
    float scale = normal.a * g_material.controls.z;
#if COLORMODULATE
    scale *= i.color.a;
#endif
    float2 refractUv = normal.xy * scale + refractUvNoWarp;

    float3 result;
#if BLUR
    // Four taps do the work of nine: the first sample covers a 2x2 block through the bilinear filter, the next two
    // 1x2 and 2x1 blocks, the last the corner (refract_ps2x.fxc has the derivation).
    float2 upperLocation = refractUv - float2(HalfBlurFraction, HalfBlurFraction);
    float2 rightLocation = refractUv + float2(BlurFraction, -HalfBlurFraction);
    float2 lowerLocation = refractUv + float2(-HalfBlurFraction, BlurFraction);
    float2 cornerLocation = refractUv + float2(BlurFraction, BlurFraction);
    result = g_refractSource.Sample(g_refractSampler, upperLocation).rgb * 0.4444444f;
    result += g_refractSource.Sample(g_refractSampler, rightLocation).rgb * 0.2222222f;
    result += g_refractSource.Sample(g_refractSampler, lowerLocation).rgb * 0.2222222f;
    result += g_refractSource.Sample(g_refractSampler, cornerLocation).rgb * 0.1111111f;
    float3 unblurredColor = g_refractSource.Sample(g_refractSampler, refractUvNoWarp).rgb;
    result = lerp(unblurredColor, result * refractTint, blend);
#elif MASKED
    // The masked pass is blended by the source's own alpha (the renderer sets the blend state).
    float4 maskedResult = g_refractSource.Sample(g_refractSampler, refractUv);
    float4 masked;
    masked.rgb = BlendPixelFog(maskedResult.rgb, fogFactor, fogType);
    masked.a = maskedResult.a;
    return masked;
#else
    float3 colorWarp = g_refractSource.Sample(g_refractSampler, refractUv).rgb;
    float3 colorNoWarp = g_refractSource.Sample(g_refractSampler, refractUvNoWarp).rgb;
    colorWarp *= refractTint;
    result = lerp(colorNoWarp, colorWarp, blend);
#endif

#if CUBEMAP
    float3 worldSpaceNormal = normal.x * i.worldTangent + normal.y * i.worldBinormal + normal.z * i.worldNormal;
    float3 reflectVector = CalcReflectionVectorUnnormalized(worldSpaceNormal, i.tangentEye);
    float3 specular = g_envmap.Sample(g_envmapSampler, reflectVector).rgb;
    specular *= normal.a;
    specular *= g_material.envmapTint.rgb;
    specular = lerp(specular, specular * specular, g_material.controls.x);
    float3 greyScale = dot(specular, float3(0.299f, 0.587f, 0.114f));
    specular = lerp(greyScale, specular, g_material.controls.y);
    result += specular;
#endif

#if COLORMODULATE
    float resultAlpha = i.color.a * normal.a;
#else
    float resultAlpha = normal.a;
#endif

    float4 output;
    output.rgb = BlendPixelFog(result, fogFactor, fogType);
    output.a = g_object.drawState.y != 0 ? DepthToDestAlpha(i.worldPosProjZ.w) : resultAlpha;
    return output;
}
