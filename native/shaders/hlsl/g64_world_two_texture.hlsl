// WorldTwoTextureBlend: port of lightmappedgeneric_vs20.fxc (the vertex shader this material shares with
// LightmappedGeneric) and worldtwotextureblend_ps2x.fxc, without the flashlight and seamless mapping.
//
// Static combos (compile-time defines): DETAIL_ALPHA_MASK_BASE_TEXTURE, BUMPMAP, DIFFUSEBUMPMAP, VERTEXCOLOR, SELFILLUM.
// The stock shader blends the base texture with the detail texture by the detail's alpha; a material has to name
// a detail texture here (the stock default texture is not available), so DETAILTEXTURE is always on.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<WorldTwoTextureMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_lightmap : register(t1);
Texture2D<float4> g_detail : register(t2);
Texture2D<float4> g_bumpmap : register(t3);
SamplerState g_baseSampler : register(s0);
SamplerState g_lightmapSampler : register(s1);
SamplerState g_detailSampler : register(s2);
SamplerState g_bumpSampler : register(s3);

// The stock shader's constant: lightmaps are stored at half intensity.
static const float kOverbrightFactor = 2.0f;

struct VsInput
{
    float3 position : POSITION;
    float2 baseUv : TEXCOORD0;
    float2 lightmapUv : TEXCOORD1;
#if BUMPMAP && DIFFUSEBUMPMAP
    float2 lightmapOffset : TEXCOORD2;
#endif
#if VERTEXCOLOR
    float4 color : COLOR0;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 baseDetailUv : TEXCOORD0;      // xy base, zw detail and normal map
    float4 lightmapUv12 : TEXCOORD1;      // xy first lightmap, zw second
    float2 lightmapUv3 : TEXCOORD2;
    float4 worldPosProjZ : TEXCOORD3;
    float4 vertexColor : COLOR0;
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);
    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);

#if BUMPMAP && DIFFUSEBUMPMAP
    o.lightmapUv12.xy = v.lightmapUv + v.lightmapOffset;
    float2 lightmapUv2 = o.lightmapUv12.xy + v.lightmapOffset;
    o.lightmapUv3 = lightmapUv2 + v.lightmapOffset;
    o.lightmapUv12.zw = float2(lightmapUv2.y, lightmapUv2.x);   // reversed, as the stock shader
#else
    o.lightmapUv12 = float4(v.lightmapUv, 0, 0);
    o.lightmapUv3 = 0;
#endif

    // The material's alpha modulates the vertex alpha; the stock shader's fast path (no modulation) gives the same result.
#if VERTEXCOLOR
    o.vertexColor = float4(v.color.rgb, v.color.a * g_material.common.tint.a);
#else
    o.vertexColor = float4(1, 1, 1, g_material.common.tint.a);
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float3 lightmapColor1, lightmapColor2 = 1.0f, lightmapColor3 = 1.0f;
    lightmapColor1 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.xy).rgb;
#if BUMPMAP && DIFFUSEBUMPMAP
    lightmapColor2 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.wz).rgb;   // reversed order
    lightmapColor3 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv3).rgb;
#endif

    float4 detailColor = g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseDetailUv.xy);
#if DETAIL_ALPHA_MASK_BASE_TEXTURE
    // Where the detail is transparent no base texture shows; where it is opaque the result is base * detail.
    baseColor.rgb = saturate(saturate(baseColor.rgb * 2) * detailColor.a + (1 - detailColor.a));
    baseColor.rgb *= detailColor.rgb;
#else
    baseColor.rgb = lerp(baseColor.rgb, detailColor.rgb, detailColor.a);
#endif

    // The stock shader does not normalise this normal
    float3 normal = float3(0.0f, 0.0f, 1.0f);
#if BUMPMAP
    normal = 2.0f * g_bumpmap.Sample(g_bumpSampler, i.baseDetailUv.zw).rgb - 1.0f;
#endif

    float3 albedo = baseColor.rgb;
    float alpha = 1.0f;
#if !SELFILLUM
    alpha *= baseColor.a;
#endif
    albedo *= i.vertexColor.rgb;
    alpha *= i.vertexColor.a;

    float3 diffuseLighting;
#if BUMPMAP && DIFFUSEBUMPMAP
    float dot1 = saturate(dot(normal, bumpBasis[0]));
    float dot2 = saturate(dot(normal, bumpBasis[1]));
    float dot3 = saturate(dot(normal, bumpBasis[2]));
    float sum = dot1 + dot2 + dot3;
    diffuseLighting = dot1 * lightmapColor1 + dot2 * lightmapColor2 + dot3 * lightmapColor3;
    diffuseLighting *= 1.0f / sum;
#else
    diffuseLighting = lightmapColor1;
#endif
    diffuseLighting *= kOverbrightFactor;

    float3 result = albedo * diffuseLighting;
#if SELFILLUM
    result = lerp(result, g_material.selfIllumTint.rgb * albedo, baseColor.a);
#endif

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    if (g_object.drawState.z != 0 && fogType == G64_PIXEL_FOG_HEIGHT)
        alpha = fogFactor;
    bool writeDepthToAlpha = g_object.drawState.y != 0 && g_object.drawState.z == 0;

    float4 output;
    output.rgb = BlendPixelFog(result * g_frame.lightScale.x, fogFactor, fogType);
    output.a = writeDepthToAlpha ? DepthToDestAlpha(i.worldPosProjZ.w) : alpha;
    if (g_material.common.alphaParams.w != 0.0f)
        clip(output.a - g_material.common.alphaParams.x);
    return output;
}
