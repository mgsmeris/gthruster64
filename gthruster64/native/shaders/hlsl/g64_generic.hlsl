// UnlitGeneric and VertexLitGeneric: port of vertexlit_and_unlit_generic_vs20.fxc and
// vertexlit_and_unlit_generic_ps2x.fxc without flashlight, bump, phong, seamless mapping,
// distance alpha, depth feathering and morphing. The stock shader serves both materials, and so
// does this one: DIFFUSELIGHTING says whether the vertex shader lights the vertices.
//
// Static combos (compile-time defines): DIFFUSELIGHTING, VERTEXCOLOR, SKINNING, CUBEMAP,
// HALFLAMBERT, DYNAMIC_LIGHT, STATIC_LIGHT_VERTEX, DONT_GAMMA_CONVERT_VERTEX_COLOR,
// SEPARATE_DETAIL_UVS, DETAILTEXTURE, DETAIL_BLEND_MODE, ENVMAPMASK, BASEALPHAENVMAPMASK,
// SELFILLUM, SELFILLUMMASK, BLENDTINTBYBASEALPHA, ALPHATEST.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<GenericMaterial> g_material : register(b2);
ConstantBuffer<LightingConstants> g_lighting : register(b3);
ConstantBuffer<BoneConstants> g_bones : register(b4);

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
};

// common_vs_fxc.h AmbientLight
float3 AmbientLight(float3 worldNormal)
{
    float3 nSquared = worldNormal * worldNormal;
    uint3 isNegative = worldNormal < 0.0f;
    return nSquared.x * g_lighting.ambientCube[isNegative.x].rgb +
           nSquared.y * g_lighting.ambientCube[2 + isNegative.y].rgb +
           nSquared.z * g_lighting.ambientCube[4 + isNegative.z].rgb;
}

// common_vs_fxc.h VertexAttenInternal
float VertexAtten(float3 worldPos, LightInfo light)
{
    float3 lightDir = light.pos.xyz - worldPos;
    float lightDistSquared = dot(lightDir, lightDir);
    float ooLightDist = rsqrt(lightDistSquared);
    lightDir *= ooLightDist;

    float3 dist = float3(1, lightDistSquared * ooLightDist, lightDistSquared);
    float distanceAtten = 1.0f / dot(light.atten.xyz, dist);

    float cosTheta = dot(light.dir.xyz, -lightDir);
    float spotAtten = (cosTheta - light.spotParams.z) * light.spotParams.w;
    spotAtten = max(0.0001f, spotAtten);
    spotAtten = pow(spotAtten, light.spotParams.x);
    spotAtten = saturate(spotAtten);

    float atten = lerp(distanceAtten, distanceAtten * spotAtten, light.dir.w);
    return lerp(atten, 1.0f, light.color.w);
}

// common_vs_fxc.h CosineTermInternal
float CosineTerm(float3 worldPos, float3 worldNormal, LightInfo light, bool halfLambert)
{
    float3 lightDir = normalize(light.pos.xyz - worldPos);
    lightDir = lerp(lightDir, -light.dir.xyz, light.color.w);
    float nDotL = dot(worldNormal, lightDir);
    if (!halfLambert)
        return max(0.0f, nDotL);
    nDotL = nDotL * 0.5f + 0.5f;
    return nDotL * nDotL;
}

// common_vs_fxc.h DoLighting
float3 DoLighting(float3 worldPos, float3 worldNormal, float3 staticLightingColor, bool staticLight, bool dynamicLight, bool halfLambert)
{
    float3 linearColor = 0;
    if (staticLight)
        linearColor += GammaToLinear(staticLightingColor * 2.0f);
    if (dynamicLight)
    {
        for (uint i = 0; i < g_lighting.lightState.x; i++)
        {
            LightInfo light = g_lighting.lights[i];
            linearColor += light.color.rgb * CosineTerm(worldPos, worldNormal, light, halfLambert) * VertexAtten(worldPos, light);
        }
        linearColor += AmbientLight(worldNormal);
    }
    return linearColor;
}

// common_vs_fxc.h SkinPositionAndNormal: three bones, weights decompressed by the renderer.
void SkinPositionAndNormal(float3 position, float3 normal, float4 weights, uint4 indices, out float3 worldPos, out float3 worldNormal)
{
#if SKINNING
    float3 w = float3(weights.x, weights.y, 1.0f - (weights.x + weights.y));
    float4 rows[3] = { float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0) };
    for (uint b = 0; b < 3; b++)
        for (uint r = 0; r < 3; r++)
            rows[r] += g_bones.bones[indices[b] * 3 + r] * w[b];
    worldPos = float3(dot(float4(position, 1), rows[0]), dot(float4(position, 1), rows[1]), dot(float4(position, 1), rows[2]));
    worldNormal = float3(dot(normal, rows[0].xyz), dot(normal, rows[1].xyz), dot(normal, rows[2].xyz));
#else
    worldPos = mul(float4(position, 1), g_object.world).xyz;
    worldNormal = mul(normal, (float3x3)g_object.world);
#endif
}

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
#if HALFLAMBERT
    bool halfLambert = true;
#else
    bool halfLambert = false;
#endif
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

    float3 diffuseModulation = g_material.common.tint.rgb;
    float3 albedo = baseColor.rgb;
#if BLENDTINTBYBASEALPHA
    float3 tintedColor = albedo * diffuseModulation;
    tintedColor = lerp(tintedColor, diffuseModulation, g_material.envmapTintTintReplace.w);
    albedo = lerp(albedo, tintedColor, baseColor.a);
#else
    albedo = albedo * diffuseModulation;
#endif

    float alpha = g_material.common.tint.a;
#if !BASEALPHAENVMAPMASK && !SELFILLUM && !BLENDTINTBYBASEALPHA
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
#if ALPHATEST
    clip(output.a - g_material.common.alphaParams.x);
#endif
    return output;
}

