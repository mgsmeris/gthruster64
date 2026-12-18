// VertexLitGeneric with a normal map or a light warp: port of vertexlit_and_unlit_generic_bump_vs20.fxc
// and vertexlit_and_unlit_generic_bump_ps2x.fxc without morphing. The flashlight pass lights with the flashlight alone. The vertex shader only passes the per-light attenuation; the pixel shader lights with
// up to four lights and the ambient cube using the normal of the normal map.
//
// Static combos (compile-time defines): SKINNING, CUBEMAP, LIGHTWARPTEXTURE, SELFILLUM, SELFILLUMFRESNEL,
// NORMALMAPALPHAENVMAPMASK, DETAILTEXTURE, FLASHLIGHT. Half lambert, $blendtintbybasealpha, the alpha test and the detail blend mode
// are material constants: the detail modes differ in a few instructions and would multiply the shader count by eight.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"
#if FLASHLIGHT
#include "g64_flashlight.hlsli"
#endif

ConstantBuffer<GenericBumpMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
TextureCube<float4> g_envmap : register(t1);
Texture2D<float4> g_detail : register(t2);
Texture2D<float4> g_bumpmap : register(t3);
Texture2D<float4> g_lightWarp : register(t9);
SamplerState g_baseSampler : register(s0);
SamplerState g_envmapSampler : register(s1);
SamplerState g_detailSampler : register(s2);
SamplerState g_bumpmapSampler : register(s3);
SamplerState g_lightWarpSampler : register(s9);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
#if SKINNING
    float4 boneWeights : BLENDWEIGHT;
    uint4 boneIndices : BLENDINDICES;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 baseDetailUv : TEXCOORD0;     // xy base, zw detail
    float4 lightAtten : TEXCOORD1;       // the attenuation of each of the four lights
    float3 worldVertToEye : TEXCOORD2;
    float3 worldNormal : TEXCOORD3;
    float4 worldTangent : TEXCOORD4;     // w is the sign of the binormal
    float4 worldPosProjZ : TEXCOORD5;
#if FLASHLIGHT
    float4 projPos : TEXCOORD6;
#endif
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos, worldNormal, worldTangent;
#if SKINNING
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, v.boneWeights, v.boneIndices, worldPos, worldNormal, worldTangent);
#else
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, 0, 0, worldPos, worldNormal, worldTangent);
#endif
    worldNormal = normalize(worldNormal);
    worldTangent = normalize(worldTangent);

    // The stock vertex format stores the binormal as the sign of cross(normal, tangent).
    const float binormalSign = dot(cross(v.normal, v.tangentS), v.tangentT) < 0.0f ? -1.0f : 1.0f;
    o.worldNormal = worldNormal;
    o.worldTangent = float4(worldTangent, binormalSign);

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);
#if FLASHLIGHT
    o.projPos = projPos;
#endif
    o.worldVertToEye = normalize(g_frame.eyePosWaterZ.xyz - worldPos);

    float atten[4] = { 0, 0, 0, 0 };
    for (uint i = 0; i < min(g_lighting.lightState.x, G64_MAX_LIGHTS); i++)
        atten[i] = VertexAtten(worldPos, g_lighting.lights[i]);
    o.lightAtten = float4(atten[0], atten[1], atten[2], atten[3]);

    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);
    return o;
}

// common_vertexlitgeneric_dx9.h DiffuseTerm
float3 DiffuseTerm(float3 worldNormal, float3 lightDir)
{
    const bool halfLambert = g_material.common.alphaParams.z != 0.0f;
#if LIGHTWARPTEXTURE
    const bool warped = true;
#else
    const bool warped = false;
#endif
    float result = DiffuseFactor(dot(worldNormal, lightDir), halfLambert, warped);
#if LIGHTWARPTEXTURE
    // The stock tex1D on a scalar reads it into both coordinates; real warp textures are one pixel high.
    return 2.0f * g_lightWarp.Sample(g_lightWarpSampler, float2(result, result)).rgb;
#else
    return result;
#endif
}
// common_vertexlitgeneric_dx9.h PixelShaderDoGeneralDiffuseLight
float3 DiffuseLight(float atten, float3 worldPos, float3 worldNormal, LightInfo light)
{
    float3 lightDir = normalize(PixelLightPosition(light) - worldPos);
    return light.color.rgb * atten * DiffuseTerm(worldNormal, lightDir);
}

// common_vertexlitgeneric_dx9.h PixelShaderDoLightingLinear without the static light and the occlusion term
float3 PixelLighting(float3 worldPos, float3 worldNormal, float4 lightAtten)
{
    float3 linearColor = 0;
    if (g_lighting.lightState.y != 0)
        linearColor += PixelAmbientLight(worldNormal);
    for (uint i = 0; i < min(g_lighting.lightState.x, G64_MAX_LIGHTS); i++)
        linearColor += DiffuseLight(lightAtten[i], worldPos, worldNormal, g_lighting.lights[i]);
    return linearColor;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float3 worldBinormal = cross(i.worldNormal, i.worldTangent.xyz) * i.worldTangent.w;

    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseDetailUv.xy);
#if DETAILTEXTURE
    float4 detailColor = g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
    baseColor = TextureCombine(baseColor, detailColor, (int)g_material.envmapContrast.y, g_material.selfIllumTintDetailBlend.w);
#endif

    float4 normalTexel = g_bumpmap.Sample(g_bumpmapSampler, i.baseDetailUv.xy);
    float3 tangentSpaceNormal = normalTexel.xyz * 2.0f - 1.0f;
#if NORMALMAPALPHAENVMAPMASK
    float specularFactor = normalTexel.a;
#else
    float specularFactor = 1.0f;
#endif

    float3 worldSpaceNormal = normalize(tangentSpaceNormal.x * i.worldTangent.xyz + tangentSpaceNormal.y * worldBinormal +
                                        tangentSpaceNormal.z * i.worldNormal);
#if FLASHLIGHT
    // The flashlight pass lights with the flashlight alone.
    float4 flashlightSpacePosition = mul(float4(i.worldPosProjZ.xyz, 1.0f), g_flashlight.worldToTexture);
    float3 diffuseLighting = DoFlashlight(i.worldPosProjZ.xyz, flashlightSpacePosition, worldSpaceNormal, i.projPos.xy / i.projPos.w, true);
#else
    float3 diffuseLighting = PixelLighting(i.worldPosProjZ.xyz, worldSpaceNormal, i.lightAtten);
#endif

    float3 diffuseModulation = g_material.common.tint.rgb;
    float3 albedo = baseColor.rgb;
    const bool blendTint = g_material.envmapContrast.z != 0.0f;
    if (blendTint)
    {
        float3 tintedColor = albedo * diffuseModulation;
        tintedColor = lerp(tintedColor, diffuseModulation, g_material.envmapTintTintReplace.w);
        albedo = lerp(albedo, tintedColor, baseColor.a);
    }
    else
    {
        albedo = albedo * diffuseModulation;
    }

    float alpha = g_material.common.tint.a;
#if !SELFILLUM
    if (!blendTint)
        alpha *= baseColor.a;
#endif

    float3 diffuseComponent = albedo * diffuseLighting;

#if SELFILLUM
#if SELFILLUMFRESNEL
    // The fresnel term uses the vertex normal, not the one of the normal map.
    float3 vertexNormal = normalize(i.worldNormal);
    float fresnel = PowDirect3D9(saturate(dot(vertexNormal, normalize(i.worldVertToEye))), g_material.selfIllumFresnel.z) *
                        g_material.selfIllumFresnel.x + g_material.selfIllumFresnel.y;
    float3 selfIllumComponent = g_material.selfIllumTintDetailBlend.rgb * albedo * g_material.selfIllumFresnel.w;
    diffuseComponent = lerp(diffuseComponent, selfIllumComponent, baseColor.a * saturate(fresnel));
#else
    float3 selfIllumComponent = g_material.selfIllumTintDetailBlend.rgb * albedo;
    diffuseComponent = lerp(diffuseComponent, selfIllumComponent, baseColor.a);
#endif
#endif

    float3 specularLighting = 0;
#if CUBEMAP
    {
        float3 reflectVect = CalcReflectionVectorUnnormalized(worldSpaceNormal, i.worldVertToEye);
        specularLighting = g_frame.lightScale.z * g_envmap.Sample(g_envmapSampler, reflectVect).rgb;
        specularLighting *= specularFactor;
        specularLighting *= g_material.envmapTintTintReplace.rgb;
        float3 specularLightingSquared = specularLighting * specularLighting;
        specularLighting = lerp(specularLighting, specularLightingSquared, g_material.envmapContrast.x);
        float3 greyScale = dot(specularLighting, float3(0.299f, 0.587f, 0.114f));
        specularLighting = lerp(greyScale, specularLighting, g_material.envmapSaturation.rgb);
    }
#endif

    float3 result = diffuseComponent + specularLighting;

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    alpha = lerp(alpha, fogFactor, (float)(g_object.drawState.z * fogType));

    float4 output;
    output.rgb = BlendPixelFog(result * g_frame.lightScale.x, fogFactor, fogType);
    output.a = lerp(alpha, DepthToDestAlpha(i.worldPosProjZ.w), (float)g_object.drawState.y);
    if (g_material.common.alphaParams.w != 0.0f)
        clip(output.a - g_material.common.alphaParams.x);
    return output;
}
