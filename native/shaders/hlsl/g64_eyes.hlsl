// Eyes: port of Eyes_vs20.fxc and eyes_ps2x.fxc.
//
// Static combos (compile-time defines): HALFLAMBERT is a material value here (EyesMaterial.eyeScalars.y), SKINNING,
// DYNAMIC_LIGHT and STATIC_LIGHT_VERTEX as in the other vertex-lit programs. The flex stream (morph deltas) and the
// episode one intro warp are not ported.
//
// The glint is damped by the luminance of the model's ambient cube, which the stock engine computes on the CPU
// (GetAmbientLightCubeLuminance): the mean over the six faces of dot(face, (0.3, 0.59, 0.11)), saturated, and smoothed
// to zero below 0.01.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"

ConstantBuffer<EyesMaterial> g_material : register(b2);

Texture2D<float4> g_base : register(t0);
Texture2D<float4> g_iris : register(t1);
Texture2D<float4> g_glint : register(t2);
SamplerState g_baseSampler : register(s0);
SamplerState g_irisSampler : register(s1);
SamplerState g_glintSampler : register(s2);

struct VsInput
{
    float3 position : POSITION;
    float2 baseUv : TEXCOORD0;
#if SKINNING
    float4 boneWeights : BLENDWEIGHT;
    uint4 boneIndices : BLENDINDICES;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 baseUv : TEXCOORD0;
    float2 irisUv : TEXCOORD1;
    float2 glintUv : TEXCOORD2;
    float3 lighting : TEXCOORD3;
    float glintDamping : TEXCOORD4;
    float4 worldPosProjZ : TEXCOORD7;
};

float GlintDamping()
{
    const float3 luminance = float3(0.3f, 0.59f, 0.11f);
    float sum = 0.0f;
    [unroll] for (int face = 0; face < 6; face++)
        sum += dot(g_lighting.ambientCube[face].rgb, luminance);
    float damping = saturate(sum / 6.0f);
    const float dim = 0.01f;
    if (damping > dim)
        return 1.0f;
    float t = saturate(damping / dim);
    return damping * (t * t * (3.0f - 2.0f * t));
}

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
#if DYNAMIC_LIGHT
    bool dynamicLight = true;
#else
    bool dynamicLight = false;
#endif
    // The stock shader lights with a black baked colour: the static light flag only makes the ambient cube count.
#if STATIC_LIGHT_VERTEX
    bool staticLight = true;
#else
    bool staticLight = false;
#endif
    float3 staticLightColor = 0;

    // The stock shader skins a dummy normal along with the position (the flashlight needs the same invariance).
    float3 worldPos, dummyNormal;
#if SKINNING
    SkinPositionAndNormal(v.position, v.position, v.boneWeights, v.boneIndices, worldPos, dummyNormal);
#else
    SkinPositionAndNormal(v.position, v.position, 0, 0, worldPos, dummyNormal);
#endif

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);

    // The normal of an eyeball vertex points away from the eye origin, flattened along the eye's up axis.
    float3 worldNormal = worldPos - g_material.eyeOrigin.xyz;
    float normalDotUp = -dot(worldNormal, g_material.eyeUp.xyz) * 0.5f;
    worldNormal = normalize(normalDotUp * g_material.eyeUp.xyz + worldNormal);

    o.lighting = DoLighting(worldPos, worldNormal, staticLightColor, staticLight, dynamicLight, g_material.eyeScalars.y != 0.0f);

    const float4 position = float4(worldPos, 1);
    o.baseUv = v.baseUv;
    o.irisUv = float2(dot(g_material.irisU, position), dot(g_material.irisV, position));
    o.glintUv = float2(dot(g_material.glintU, position), dot(g_material.glintV, position));
    o.glintDamping = GlintDamping();
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 baseSample = g_base.Sample(g_baseSampler, i.baseUv);
    float4 glintSample = g_glint.Sample(g_glintSampler, i.glintUv);
    float4 irisSample = g_iris.Sample(g_irisSampler, i.irisUv);

    float4 result;
    result.rgb = lerp(baseSample.rgb, irisSample.rgb, irisSample.a);
    result.rgb *= i.lighting;
    result.rgb += glintSample.rgb * i.glintDamping;
    result.a = baseSample.a;

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    float4 output;
    output.rgb = BlendPixelFog(result.rgb * g_frame.lightScale.x, fogFactor, fogType);
    output.a = g_object.drawState.y != 0 ? DepthToDestAlpha(i.worldPosProjZ.w) : result.a;
    return output;
}
