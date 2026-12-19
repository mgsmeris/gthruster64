// DecalModulate: the gamma-space sprite shader's arithmetic (sprite_vs20.fxc and sprite_ps2x.fxc with SRGB 0, the constant
// colour and the vertex colour) without the light scale, drawn with the modulating blend of the decal passes into the
// target's non-sRGB view (PassState.gammaTarget). The Source SDK ships no source for this shader (docs/g64shaders.md
// section 2.3), so this follows the way the stock engine draws it: the target times the texture times twice, with fog
// fading toward grey, the colour that leaves the target as it is. Everything is gamma: the texture is read without sRGB
// conversion and the vertex colour is not linearised.
//
// Static combos (compile-time defines): VERTEXCOLOR.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<DecalModulateMaterial> g_material : register(b2);
Texture2D<float4> g_baseTexture : register(t0);
SamplerState g_baseSampler : register(s0);

struct VsInput
{
    float3 position : POSITION;
#if VERTEXCOLOR
    float4 color : COLOR0;
#endif
    float2 baseUv : TEXCOORD0;
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 baseUv : TEXCOORD0;
#if VERTEXCOLOR
    float4 color : TEXCOORD1;
#endif
    float4 worldPosProjZ : TEXCOORD2;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);
    o.baseUv = v.baseUv;
#if VERTEXCOLOR
    o.color = v.color;
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 sample = g_baseTexture.Sample(g_baseSampler, i.baseUv);
#if VERTEXCOLOR
    sample *= i.color;
#endif
    sample *= g_material.common.tint;

    float fogFactor = PixelFogFactor(g_object.drawState.x, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    float4 result;
    result.rgb = BlendPixelFog(sample.rgb, fogFactor, g_object.drawState.x);
    result.a = sample.a;
    return result;
}
