// The flashlight pass of LightmappedGeneric and WorldVertexTransition: what the stock engine draws with
// lightmappedgeneric_flashlight_vs20.fxc and its flashlight pixel shader. The pixel shader's source is not in the
// SDK, so the pass is written from the vertex shader, the C++ that sets it up (CBaseVSShader::DrawFlashlight_dx90)
// and the DoFlashlight function every other flashlight shader calls: the base texture (blended with the second
// one by the vertex alpha, combined with the detail texture) times the flashlight, with or without a normal map.
//
// Static combos (compile-time defines): NORMALMAP, WORLDVERTEXTRANSITION, DETAILTEXTURE, DETAIL_BLEND_MODE (0 or 1).
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_flashlight.hlsli"

// The vertex shader does not build with the pixel-only combo.
#ifndef DETAIL_BLEND_MODE
#define DETAIL_BLEND_MODE 0
#endif

ConstantBuffer<WorldFlashlightMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_detail : register(t2);
Texture2D<float4> g_baseTexture2 : register(t3);
Texture2D<float4> g_bumpMap : register(t6);
SamplerState g_baseSampler : register(s0);
SamplerState g_detailSampler : register(s2);
SamplerState g_baseSampler2 : register(s3);
SamplerState g_bumpSampler : register(s6);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
#if WORLDVERTEXTRANSITION
    float4 color : COLOR0;
#endif
#if NORMALMAP
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 baseUv : TEXCOORD0;
    float2 normalMapUv : TEXCOORD1;
    float2 detailUv : TEXCOORD2;
    float3 lightVector : TEXCOORD3;      // to the flashlight, in tangent space with a normal map, in world space without
    float3 worldNormal : TEXCOORD4;
    float4 worldPosBlend : TEXCOORD5;    // xyz world position, w the vertex alpha that blends the two base textures
    float4 projPos : TEXCOORD6;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    float3 worldNormal = mul(v.normal, (float3x3)g_object.world);
    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.projPos = projPos;
    o.worldNormal = worldNormal;
    o.baseUv = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.detailUv = TransformTexCoord(v.baseUv, g_material.detailTransform);
#if DETAILTEXTURE
    o.normalMapUv = o.baseUv;
#else
    o.normalMapUv = TransformTexCoord(v.baseUv, g_material.bumpTransform);
#endif

    float3 worldPosToLight = g_flashlight.position.xyz - worldPos;
#if NORMALMAP
    float3 worldTangentS = mul(v.tangentS, (float3x3)g_object.world);
    float3 worldTangentT = mul(v.tangentT, (float3x3)g_object.world);
    o.lightVector = float3(dot(worldPosToLight, worldTangentS), dot(worldPosToLight, worldTangentT), dot(worldPosToLight, worldNormal));
#else
    o.lightVector = worldPosToLight;
#endif
#if WORLDVERTEXTRANSITION
    o.worldPosBlend = float4(worldPos, v.color.w);
#else
    o.worldPosBlend = float4(worldPos, 1.0f);
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseUv);
#if WORLDVERTEXTRANSITION
    baseColor = lerp(baseColor, g_baseTexture2.Sample(g_baseSampler2, i.baseUv), i.worldPosBlend.w);
#endif
#if DETAILTEXTURE
    float4 detailColor = g_detail.Sample(g_detailSampler, i.detailUv);
    detailColor.rgb *= g_material.detailTintBlend.rgb;
    baseColor = TextureCombine(baseColor, detailColor, DETAIL_BLEND_MODE, g_material.detailTintBlend.w);
#endif

    float3 worldPos = i.worldPosBlend.xyz;
    float4 flashlightSpacePosition = mul(float4(worldPos, 1.0f), g_flashlight.worldToTexture);
    float2 screenPos = i.projPos.xy / i.projPos.w;
#if NORMALMAP
    // The normal map lights through the light vector in tangent space, which the vertex shader computed.
    float3 tangentNormal = g_bumpMap.Sample(g_bumpSampler, i.normalMapUv).xyz * 2.0f - 1.0f;
    float3 flashlight = DoFlashlight(worldPos, flashlightSpacePosition, float3(0, 0, 1), screenPos, false);
    flashlight *= saturate(dot(tangentNormal, normalize(i.lightVector)) + g_flashlight.color.w);
#else
    float3 flashlight = DoFlashlight(worldPos, flashlightSpacePosition, normalize(i.worldNormal), screenPos, true);
#endif

    float eyeZ = g_frame.eyePosWaterZ.z;
    float fogFactor = PixelFogFactor(g_object.drawState.x, eyeZ, worldPos.z, i.projPos.z);
    float4 result;
    result.rgb = BlendPixelFog(baseColor.rgb * flashlight * g_frame.lightScale.x, fogFactor, g_object.drawState.x);
    result.a = baseColor.a * g_material.common.tint.a;
    if (g_material.common.alphaParams.w != 0.0f)
        clip(result.a - g_material.common.alphaParams.x);
    return result;
}
