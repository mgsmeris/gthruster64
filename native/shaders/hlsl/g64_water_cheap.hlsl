// Water, the cheap pass: port of WaterCheap_vs20.fxc and WaterCheap_ps2x.fxc.
//
// Static combos (compile-time defines): BLEND (the pass is drawn over the expensive one, faded by distance and
// Fresnel), REFRACTALPHA (the refraction target's depth fades the edge of the water), FRESNEL, MULTITEXTURE and
// SRGB (the pass works in linear HDR; without it the stock shader writes gamma values to a target without sRGB
// conversion, so the result goes in as the linear value that converts back to it).
// The stock shader reads the unblended pass's normalised eye vector from a normalisation cube map; this port normalises
// exactly (docs/g64shaders.md, section 3, gives the tolerance of the test against the 8 bit cube map).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<WaterCheapMaterial> g_material : register(b2);

TextureCube<float4> g_envmap : register(t0);
Texture2D<float4> g_normalMap : register(t1);
Texture2D<float4> g_refractTexture : register(t2);
SamplerState g_envmapSampler : register(s0);
SamplerState g_normalSampler : register(s1);
SamplerState g_refractSampler : register(s2);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 normalMapUv : TEXCOORD0;
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 normalMapUv : TEXCOORD0;
    float3 worldEye : TEXCOORD1;
    float3 tangentToWorld0 : TEXCOORD2;
    float3 tangentToWorld1 : TEXCOORD3;
    float3 tangentToWorld2 : TEXCOORD4;
    float4 refractWProjZ : TEXCOORD5;
    float4 extraBumpUv : TEXCOORD6;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;

#if BLEND && REFRACTALPHA
    o.refractWProjZ.xy = (float2(projPos.x, -projPos.y) + projPos.w) * 0.5f;
    o.refractWProjZ.z = projPos.w;
#else
    o.refractWProjZ.xyz = 0;
#endif
    o.refractWProjZ.w = projPos.z;

    float3x3 worldRotation = (float3x3)g_object.world;
    o.tangentToWorld0 = mul(v.tangentS, worldRotation);
    o.tangentToWorld1 = mul(v.tangentT, worldRotation);
    o.tangentToWorld2 = mul(v.normal, worldRotation);
    o.worldEye = g_frame.eyePosWaterZ.xyz - worldPos;

    o.normalMapUv = v.normalMapUv;
    float4 scrollOffsets = g_frame.time.x * g_material.scroll;
    float f45x = v.normalMapUv.x + v.normalMapUv.y;
    float f45y = v.normalMapUv.y - v.normalMapUv.x;
    o.extraBumpUv = float4(f45x * 0.1f + scrollOffsets.x, f45y * 0.1f + scrollOffsets.y,
                           v.normalMapUv.y * 0.45f + scrollOffsets.z, v.normalMapUv.x * 0.45f + scrollOffsets.w);
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
#if MULTITEXTURE
    float3 tangentNormal = g_normalMap.Sample(g_normalSampler, i.normalMapUv).xyz;
    float3 tangentNormal1 = g_normalMap.Sample(g_normalSampler, i.extraBumpUv.xy).xyz;
    float3 tangentNormal2 = g_normalMap.Sample(g_normalSampler, i.extraBumpUv.zw).xyz;
    tangentNormal = 0.33f * (tangentNormal + tangentNormal1 + tangentNormal2);
    tangentNormal = 2.0f * tangentNormal - 1.0f;
#else
    float3 tangentNormal = g_normalMap.Sample(g_normalSampler, i.normalMapUv).xyz * 2.0f - 1.0f;
#endif
    float3 worldNormal = tangentNormal.x * i.tangentToWorld0 + tangentNormal.y * i.tangentToWorld1 + tangentNormal.z * i.tangentToWorld2;

    float worldDistance = length(i.worldEye);
    float3 worldEye = i.worldEye / worldDistance;

    float3 reflectVector = CalcReflectionVectorUnnormalized(worldNormal, worldEye);
    float3 specular = g_frame.lightScale.z * g_envmap.Sample(g_envmapSampler, reflectVector).rgb;
    specular *= g_material.reflectTint.rgb;

#if FRESNEL
    float oneMinusDot = 1.0f - max(0.0f, dot(worldEye, worldNormal));
    float fresnelFactor = oneMinusDot * oneMinusDot;
    fresnelFactor *= fresnelFactor;
    fresnelFactor *= oneMinusDot;
#else
    float fresnelFactor = g_material.reflectTint.a;
#endif

    float alpha;
#if BLEND
    float reflectAmount = saturate(worldDistance * g_material.distanceFade.y - g_material.distanceFade.z);
    alpha = saturate(fresnelFactor + reflectAmount);
#if REFRACTALPHA
    float ooW = 1.0f / i.refractWProjZ.z;
    float depth = g_refractTexture.Sample(g_refractSampler, i.refractWProjZ.xy * ooW).a;
    // Fade on the border between the water and the land.
    alpha *= saturate((depth - 0.05f) * 20.0f);
#endif
#else
    alpha = 1.0f;
#if SRGB
    specular = lerp(GammaToLinear(g_material.fogColor.rgb), specular, fresnelFactor);
#else
    specular = lerp(g_material.fogColor.rgb, specular, fresnelFactor);
#endif
#endif

    uint fogType = g_object.drawState.x;
    float fogFactor = fogType == G64_FOG_RANGE ? RangeFogFactor(i.refractWProjZ.w, g_frame.fogParams.x, g_frame.fogParams.z, g_frame.fogParams.w) : 0.0f;

    float4 result;
    result.rgb = BlendPixelFog(specular * g_frame.lightScale.x, fogFactor, fogType);
    result.a = alpha;
#if !SRGB
    result.rgb = SrgbToLinear(saturate(result.rgb));
#endif
    return result;
}
