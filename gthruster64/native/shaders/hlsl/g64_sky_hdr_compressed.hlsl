// Sky_HDR_DX9, compressed texture method A (a texture whose alpha holds an exposure scale for its colour): port of
// sky_vs20.fxc with its texel offsets and sky_hdr_compressed_rgbs_ps2x.fxc. The pixel shader scales each of four texels
// by its alpha and filters them by hand, so the texture is read without sRGB conversion and without hardware filtering
// of the scaled colour. The sky is never fogged.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<SkyHdrCompressedMaterial> g_material : register(b2);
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
    float2 baseUv00 : TEXCOORD0;
    float2 baseUv01 : TEXCOORD1;
    float2 baseUv10 : TEXCOORD2;
    float2 baseUv11 : TEXCOORD3;
    float2 baseUvInPixels : TEXCOORD4;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    o.position = mul(float4(worldPos, 1), g_frame.viewProj);

    float4 uv = float4(v.baseUv, 0, 1);
    float2 baseUv = float2(dot(uv, g_material.baseTransform[0]), dot(uv, g_material.baseTransform[1]));
    const float2 texelOffset = g_material.textureSizeInfo.xy;
    o.baseUv00 = baseUv - texelOffset;
    o.baseUv10 = baseUv + float2(texelOffset.x, -texelOffset.y);
    o.baseUv01 = baseUv + float2(-texelOffset.x, texelOffset.y);
    o.baseUv11 = baseUv + texelOffset;
    o.baseUvInPixels = o.baseUv00 * g_material.textureSizeInfo.zw;
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 s00 = g_baseTexture.Sample(g_baseSampler, i.baseUv00);
    float4 s10 = g_baseTexture.Sample(g_baseSampler, i.baseUv10);
    float4 s01 = g_baseTexture.Sample(g_baseSampler, i.baseUv01);
    float4 s11 = g_baseTexture.Sample(g_baseSampler, i.baseUv11);
    float2 fracCoord = frac(i.baseUvInPixels);
    s00.rgb *= s00.a;
    s10.rgb *= s10.a;
    s00.rgb = lerp(s00.rgb, s10.rgb, fracCoord.x);
    s01.rgb *= s01.a;
    s11.rgb *= s11.a;
    s01.rgb = lerp(s01.rgb, s11.rgb, fracCoord.x);
    float3 result = lerp(s00.rgb, s01.rgb, fracCoord.y);

    float4 output;
    output.rgb = g_material.inputScale.rgb * result * g_frame.lightScale.x;
    output.a = lerp(1.0f, saturate(DepthToDestAlpha(SkyProjZ)), (float)g_object.drawState.y);
    return output;
}
