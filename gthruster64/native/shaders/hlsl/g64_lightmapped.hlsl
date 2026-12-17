// LightmappedGeneric and WorldVertexTransition: port of lightmappedgeneric_vs20.fxc and
// lightmappedgeneric_ps2_3_x.h for the materials without a bump map.
//
// Static combos (compile-time defines): BASETEXTURE2, DETAILTEXTURE, DETAIL_BLEND_MODE,
// CUBEMAP, ENVMAPMASK, BASEALPHAENVMAPMASK, SELFILLUM, VERTEXCOLOR, ALPHATEST.
// Dynamic combos of the stock shader are data here: the fog type, depth and water fog written
// to destination alpha come from ObjectConstants; FASTPATH, FASTPATHENVMAPCONTRAST and the
// fresnel and saturation constants are resolved by LightmappedShader::Prepare into the
// material constants, so the pixel shader has one code path for them.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<LightmappedMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_lightmap : register(t1);
TextureCube<float4> g_envmap : register(t2);
Texture2D<float4> g_baseTexture2 : register(t3);
Texture2D<float4> g_detail : register(t4);
Texture2D<float4> g_envmapMask : register(t5);
SamplerState g_baseSampler : register(s0);
SamplerState g_lightmapSampler : register(s1);
SamplerState g_envmapSampler : register(s2);
SamplerState g_baseSampler2 : register(s3);
SamplerState g_detailSampler : register(s4);
SamplerState g_envmapMaskSampler : register(s5);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
    float2 lightmapUv : TEXCOORD1;
#if VERTEXCOLOR || BASETEXTURE2
    float4 color : COLOR0;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 baseDetailUv : TEXCOORD0;      // xy base, zw detail
    float4 lightmapMaskUv : TEXCOORD1;    // xy lightmap, zw envmap mask
    float4 worldPosProjZ : TEXCOORD2;
    float4 normalBlend : TEXCOORD3;       // xyz world normal, w the vertex alpha that blends the two textures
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
    o.normalBlend.xyz = mul(v.normal, (float3x3)g_object.world);

    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);
    o.lightmapMaskUv.xy = v.lightmapUv;
#if ENVMAPMASK
    o.lightmapMaskUv.zw = TransformTexCoord(v.baseUv, g_material.envmapMaskTransform);
#else
    o.lightmapMaskUv.zw = 0;
#endif

    // The stock shader's fast path takes the vertex colour as it is; the other path multiplies
    // its alpha by the material alpha (unless that alpha is the texture blend factor).
    float modulationAlpha = g_material.common.tint.a;
    bool fastPath = g_material.vertexState.x != 0;
#if VERTEXCOLOR
    if (fastPath)
        o.vertexColor = v.color;
    else
    {
#if BASETEXTURE2
        o.vertexColor = float4(v.color.rgb, modulationAlpha);
#else
        o.vertexColor = float4(v.color.rgb, v.color.a * modulationAlpha);
#endif
    }
#else
    o.vertexColor = float4(1, 1, 1, modulationAlpha);
#endif
#if BASETEXTURE2
    o.normalBlend.w = v.color.a;
#else
    o.normalBlend.w = 0;
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseDetailUv.xy);
    float3 lightmapColor = g_lightmap.Sample(g_lightmapSampler, i.lightmapMaskUv.xy).rgb;

#if DETAILTEXTURE
    float4 detailColor = float4(g_material.detailTintBlend.rgb, 1.0f) * g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
#endif

    float blendedAlpha = baseColor.a;
#if BASETEXTURE2
    float4 baseColor2 = g_baseTexture2.Sample(g_baseSampler2, i.baseDetailUv.xy);
    float blendFactor = i.normalBlend.w;
    baseColor.rgb = lerp(baseColor.rgb, baseColor2.rgb, blendFactor);
    blendedAlpha = lerp(baseColor.a, baseColor2.a, blendFactor);
#endif

    float3 specularFactor = 1.0f;
#if ENVMAPMASK
    specularFactor *= g_envmapMask.Sample(g_envmapMaskSampler, i.lightmapMaskUv.zw).xyz;
#endif
#if BASEALPHAENVMAPMASK
    specularFactor *= 1.0f - blendedAlpha;
#endif

    float4 albedo = baseColor;
    float alpha = 1.0f;
#if !BASEALPHAENVMAPMASK && !SELFILLUM
    alpha *= baseColor.a;
#endif

#if DETAILTEXTURE
    albedo = TextureCombine(albedo, detailColor, DETAIL_BLEND_MODE, g_material.detailTintBlend.w);
#endif

    // The vertex colour holds the modulation colour and the vertex colour together.
    albedo.rgb *= i.vertexColor.rgb;
    float alpha2 = g_material.common.alphaParams.y;
    alpha *= i.vertexColor.a * alpha2;

    float3 lightmapTint = g_material.common.tint.rgb * g_frame.lightScale.y;
    float3 diffuseLighting = lightmapColor * lightmapTint;
    float3 diffuseComponent = albedo.rgb * diffuseLighting;

#if SELFILLUM
    float3 selfIllumComponent = g_material.selfIllumTint.rgb * albedo.rgb;
    diffuseComponent = lerp(diffuseComponent, selfIllumComponent, baseColor.a);
#endif

    float3 specularLighting = 0;
#if CUBEMAP
    {
        float3 worldNormal = i.normalBlend.xyz;
        float3 worldVertToEye = g_frame.eyePosWaterZ.xyz - i.worldPosProjZ.xyz;
        float3 reflectVect = CalcReflectionVectorUnnormalized(worldNormal, worldVertToEye);

        float3 eyeVect = normalize(worldVertToEye);
        float fresnel = 1.0f - dot(worldNormal, eyeVect);
        fresnel = pow(fresnel, 5.0f);
        fresnel = fresnel * g_material.envmapParams.w + g_material.envmapParams.z;

        specularLighting = g_frame.lightScale.z * g_envmap.Sample(g_envmapSampler, reflectVect).rgb;
        specularLighting *= specularFactor;
        specularLighting *= g_material.envmapTint.rgb;
        float3 specularLightingSquared = specularLighting * specularLighting;
        specularLighting = lerp(specularLighting, specularLightingSquared, g_material.envmapParams.x);
        float3 greyScale = dot(specularLighting, float3(0.299f, 0.587f, 0.114f));
        specularLighting = lerp(greyScale, specularLighting, g_material.envmapParams.y);
        specularLighting *= fresnel;
    }
#endif

    float3 result = diffuseComponent + specularLighting;

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    if (g_object.drawState.z != 0 && fogType == G64_PIXEL_FOG_HEIGHT)
        alpha = fogFactor;
    bool writeDepthToAlpha = g_object.drawState.y != 0 && g_object.drawState.z == 0;

    float4 output;
    output.rgb = BlendPixelFog(result * g_frame.lightScale.x, fogFactor, fogType);
    output.a = writeDepthToAlpha ? DepthToDestAlpha(i.worldPosProjZ.w) : alpha;
#if ALPHATEST
    clip(output.a - g_material.common.alphaParams.x);
#endif
    return output;
}
