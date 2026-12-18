// Sprite: port of sprite_vs20.fxc and sprite_ps2x.fxc.
//
// Static combos (compile-time defines): VERTEXCOLOR, CONSTANTCOLOR, SRGB.
// The fog type and the HDR scale arrive per draw and per material, not as combos.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<SpriteMaterial> g_material : register(b2);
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
    float4 color : TEXCOORD1;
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
#if SRGB
    o.color = float4(GammaToLinear(v.color.rgb), v.color.a);
#else
    o.color = v.color;
#endif
#else
    o.color = 0;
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
#if CONSTANTCOLOR
    sample *= g_material.common.tint;
#endif
    sample.rgb *= g_material.hdrColorScale.x;

    float eyeZ = g_frame.eyePosWaterZ.z;
    float fogFactor = PixelFogFactor(g_object.drawState.x, eyeZ, i.worldPosProjZ.z, i.worldPosProjZ.w);
#if SRGB
    float lightScale = g_frame.lightScale.x;
#else
    float lightScale = g_frame.lightScale.w;
#endif
    float4 result;
    result.rgb = BlendPixelFog(sample.rgb * lightScale, fogFactor, g_object.drawState.x);
    result.a = sample.a;
#if !SRGB
    // The stock shader writes gamma values to a target without sRGB conversion; ours converts
    // on write, so the gamma value goes in as the linear value that converts back to it.
    result.rgb = SrgbToLinear(saturate(result.rgb));
#endif
    return result;
}
