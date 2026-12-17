// Sky: port of sky_vs20.fxc and sky_ps2x.fxc.
//
// The stock vertex shader also emits three more texel-offset coordinates that its pixel shader never reads
// (the offsets are zero), so the sky has one texture coordinate. The sky is never fogged.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<SkyMaterial> g_material : register(b2);
Texture2D<float4> g_baseTexture : register(t0);
SamplerState g_baseSampler : register(s0);

// A projected depth that every depth-to-alpha scale saturates, the stock shader's 1e20.
static const float SkyProjZ = 1e20f;

struct VsInput
{
    float3 position : POSITION;
    float2 baseUv : TEXCOORD0;
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 baseUv : TEXCOORD0;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    o.position = mul(float4(worldPos, 1), g_frame.viewProj);
    float4 uv = float4(v.baseUv, 0, 1);
    o.baseUv = float2(dot(uv, g_material.baseTransform[0]), dot(uv, g_material.baseTransform[1]));
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 color = g_baseTexture.Sample(g_baseSampler, i.baseUv);
    color.rgb *= g_material.color.rgb;
    float4 result;
    result.rgb = color.rgb * g_frame.lightScale.x;
    result.a = lerp(color.a, saturate(DepthToDestAlpha(SkyProjZ)), (float)g_object.drawState.y);
    return result;
}
