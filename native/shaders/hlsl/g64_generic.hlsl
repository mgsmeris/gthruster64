// UnlitGeneric and VertexLitGeneric: port of vertexlit_and_unlit_generic_vs20.fxc and
// vertexlit_and_unlit_generic_ps2x.fxc without bump, phong, seamless mapping,
// distance alpha, depth feathering and morphing. The stock shader serves both materials, and so
// does this one: DIFFUSELIGHTING says whether the vertex shader lights the vertices.
//
// Static combos (compile-time defines): DIFFUSELIGHTING, VERTEXCOLOR, SKINNING, CUBEMAP,
// DYNAMIC_LIGHT, STATIC_LIGHT_VERTEX, DONT_GAMMA_CONVERT_VERTEX_COLOR,
// SEPARATE_DETAIL_UVS, DETAILTEXTURE, DETAIL_BLEND_MODE, ENVMAPMASK, BASEALPHAENVMAPMASK,
// SELFILLUM, SELFILLUMMASK. Half lambert, $blendtintbybasealpha and the alpha test are material constants.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"
#if FLASHLIGHT
#include "g64_flashlight.hlsli"
#endif

ConstantBuffer<GenericMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
TextureCube<float4> g_envmap : register(t1);
Texture2D<float4> g_detail : register(t2);
Texture2D<float4> g_envmapMask : register(t4);
Texture2D<float4> g_selfIllumMask : register(t11);
SamplerState g_baseSampler : register(s0);
SamplerState g_envmapSampler : register(s1);
SamplerState g_detailSampler : register(s2);
SamplerState g_envmapMaskSampler : register(s4);
SamplerState g_selfIllumMaskSampler : register(s11);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
#if SEPARATE_DETAIL_UVS
    float2 detailUv : TEXCOORD1;
#endif
#if VERTEXCOLOR
    float4 color : COLOR0;
#endif
#if STATIC_LIGHT_VERTEX
    float3 staticLight : COLOR1;
#endif
#if SKINNING
    float4 boneWeights : BLENDWEIGHT;
    uint4 boneIndices : BLENDINDICES;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 baseDetailUv : TEXCOORD0;     // xy base, zw detail
    float4 color : TEXCOORD1;            // the vertex colour, or the vertex lighting
    float3 worldVertToEye : TEXCOORD2;
    float3 worldNormal : TEXCOORD3;
    float4 worldPosProjZ : TEXCOORD4;
#if FLASHLIGHT
    float4 projPos : TEXCOORD5;
#endif
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
#if VERTEXCOLOR
    bool vertexColor = true;
#else
    bool vertexColor = false;
#endif
#if DYNAMIC_LIGHT
    bool dynamicLight = true;
#else
    bool dynamicLight = false;
#endif
#if STATIC_LIGHT_VERTEX
    bool staticLight = true;
#else
    bool staticLight = false;
#endif
    bool halfLambert = g_material.common.alphaParams.z != 0.0f;
    bool doLighting = !vertexColor && (dynamicLight || staticLight);

    float3 worldPos, worldNormal;
#if SKINNING
    SkinPositionAndNormal(v.position, v.normal, v.boneWeights, v.boneIndices, worldPos, worldNormal);
#else
    SkinPositionAndNormal(v.position, v.normal, 0, 0, worldPos, worldNormal);
#endif
    if (!vertexColor)
        worldNormal = normalize(worldNormal);
    o.worldNormal = worldNormal;

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);
#if FLASHLIGHT
    o.projPos = projPos;
#endif
    o.worldVertToEye = g_frame.eyePosWaterZ.xyz - worldPos;

#if VERTEXCOLOR
#if DONT_GAMMA_CONVERT_VERTEX_COLOR
    o.color = v.color;
#else
    o.color = float4(GammaToLinear(v.color.rgb), v.color.a);
#endif
#else
#if STATIC_LIGHT_VERTEX
    float3 staticLightColor = v.staticLight;
#else
    float3 staticLightColor = 0;
#endif
    o.color = float4(DoLighting(worldPos, worldNormal, staticLightColor, staticLight, dynamicLight, halfLambert), 0);
#endif

    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
#if SEPARATE_DETAIL_UVS
    o.baseDetailUv.zw = v.detailUv;
#else
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseDetailUv.xy);

#if DETAILTEXTURE
    float4 detailColor = g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
    detailColor.rgb *= g_material.detailTint.rgb;
    float detailBlend = g_material.selfIllumTintDetailBlend.w;
    baseColor = TextureCombine(baseColor, detailColor, DETAIL_BLEND_MODE, detailBlend);
#endif

    float3 specularFactor = 1.0f;
#if ENVMAPMASK
    specularFactor *= g_envmapMask.Sample(g_envmapMaskSampler, i.baseDetailUv.xy).xyz;
#endif
#if BASEALPHAENVMAPMASK
    specularFactor *= 1.0f - baseColor.a;
#endif

#if DIFFUSELIGHTING || VERTEXCOLOR
    float3 diffuseLighting = i.color.rgb;
#else
    float3 diffuseLighting = 1.0f;
#endif

#if FLASHLIGHT
    // The flashlight pass lights with the flashlight alone.
    {
        float4 flashlightSpacePosition = mul(float4(i.worldPosProjZ.xyz, 1.0f), g_flashlight.worldToTexture);
        diffuseLighting = DoFlashlight(i.worldPosProjZ.xyz, flashlightSpacePosition, i.worldNormal, i.projPos.xy / i.projPos.w, true);
    }
#endif

    float3 diffuseModulation = g_material.common.tint.rgb;
    float3 albedo = baseColor.rgb;
    const bool blendTint = g_material.vertexAlpha.y != 0.0f;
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
#if !BASEALPHAENVMAPMASK && !SELFILLUM
    if (!blendTint)
        alpha *= baseColor.a;
#endif

#if VERTEXCOLOR && DIFFUSELIGHTING
    albedo *= i.color.rgb;
#endif
    alpha = lerp(alpha, alpha * i.color.a, g_material.vertexAlpha.x);

    float3 diffuseComponent = albedo * diffuseLighting;
#if DETAILTEXTURE
    diffuseComponent = TextureCombinePostLighting(diffuseComponent, detailColor, DETAIL_BLEND_MODE, detailBlend);
#endif

#if SELFILLUM
    {
#if SELFILLUMMASK
        float3 selfIllumMask = g_selfIllumMask.Sample(g_selfIllumMaskSampler, i.baseDetailUv.xy).xyz;
        selfIllumMask = lerp(baseColor.aaa, selfIllumMask, g_material.envmapSaturationMask.w);
#else
        float3 selfIllumMask = baseColor.aaa;
#endif
        diffuseComponent = lerp(diffuseComponent, g_material.selfIllumTintDetailBlend.rgb * albedo, selfIllumMask);
    }
#endif

    float3 specularLighting = 0;
#if CUBEMAP
    {
        float3 reflectVect = CalcReflectionVectorUnnormalized(i.worldNormal, i.worldVertToEye);
        specularLighting = g_frame.lightScale.z * g_envmap.Sample(g_envmapSampler, reflectVect).rgb;
        specularLighting *= specularFactor;
        specularLighting *= g_material.envmapTintTintReplace.rgb;
        float3 specularLightingSquared = specularLighting * specularLighting;
        specularLighting = lerp(specularLighting, specularLightingSquared, g_material.envmapContrast.x);
        float3 greyScale = dot(specularLighting, float3(0.299f, 0.587f, 0.114f));
        specularLighting = lerp(greyScale, specularLighting, g_material.envmapSaturationMask.rgb);
    }
#endif

    float3 result = diffuseComponent + specularLighting;

    float fogType = (float)g_object.drawState.x;
    float fogFactor = PixelFogFactorConst(fogType, g_frame.eyePosWaterZ.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    alpha = lerp(alpha, fogFactor, (float)g_object.drawState.z * fogType);
    float4 output;
    output.rgb = BlendPixelFogConst(result * g_frame.lightScale.x, fogFactor, fogType);
    output.a = lerp(alpha, DepthToDestAlpha(i.worldPosProjZ.w), (float)g_object.drawState.y);
    if (g_material.common.alphaParams.w != 0.0f)
        clip(output.a - g_material.common.alphaParams.x);
    return output;
}

