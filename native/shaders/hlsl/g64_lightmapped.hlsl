// LightmappedGeneric and WorldVertexTransition: port of lightmappedgeneric_vs20.fxc and
// lightmappedgeneric_ps2_3_x.h, with normal maps (diffuse bump over three lightmaps, self-shadowed
// bump, a second normal map blended like the second base texture, a normal map mask, the normal
// map alpha as environment map mask) and lighting warp. Not ported: seamless mapping, outline and
// soft edges, fancy and masked blending, relief mapping, the flashlight.
//
// Static combos (compile-time defines): BASETEXTURE2, DETAILTEXTURE, DETAIL_BLEND_MODE, CUBEMAP,
// ENVMAPMASK, BASEALPHAENVMAPMASK, SELFILLUM, VERTEXCOLOR, BUMPMAP (1 normal map,
// 2 self-shadowed), BUMPMAP2, BUMPMASK, DIFFUSEBUMPMAP, NORMALMAPALPHAENVMAPMASK, WARPLIGHTING.
// Dynamic combos of the stock shader are data here: the fog type, depth and water fog written
// to destination alpha come from ObjectConstants; FASTPATH, FASTPATHENVMAPCONTRAST, the fresnel
// and saturation constants, and $basetexturenoenvmap / $basetexture2noenvmap are resolved by
// LightmappedShader::Prepare into the material constants, so the pixel shader has one code path
// for them.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<LightmappedMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_lightmap : register(t1);
TextureCube<float4> g_envmap : register(t2);
Texture2D<float4> g_baseTexture2 : register(t3);
Texture2D<float4> g_detail : register(t4);
Texture2D<float4> g_envmapMask : register(t5);
Texture2D<float4> g_bumpmap : register(t6);
Texture2D<float4> g_bumpmap2 : register(t7);
Texture2D<float4> g_bumpMask : register(t8);
Texture2D<float4> g_lightWarp : register(t9);
SamplerState g_baseSampler : register(s0);
SamplerState g_lightmapSampler : register(s1);
SamplerState g_envmapSampler : register(s2);
SamplerState g_baseSampler2 : register(s3);
SamplerState g_detailSampler : register(s4);
SamplerState g_envmapMaskSampler : register(s5);
SamplerState g_bumpSampler : register(s6);
SamplerState g_bump2Sampler : register(s7);
SamplerState g_bumpMaskSampler : register(s8);
SamplerState g_lightWarpSampler : register(s9);

// The vertex alpha is the blend factor of the second base texture and of the second normal map.
#if BASETEXTURE2 || BUMPMAP2
#define BLENDFACTOR 1
#else
#define BLENDFACTOR 0
#endif

// The tangent space is only needed to turn a normal map's normal into the world space of the reflection.
#if CUBEMAP && (BUMPMAP || NORMALMAPALPHAENVMAPMASK)
#define TANGENTSPACE 1
#else
#define TANGENTSPACE 0
#endif

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
    float2 lightmapUv : TEXCOORD1;
#if BUMPMAP && DIFFUSEBUMPMAP
    float2 lightmapOffset : TEXCOORD2;
#endif
#if TANGENTSPACE
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
#endif
#if VERTEXCOLOR || BLENDFACTOR
    float4 color : COLOR0;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float4 baseDetailUv : TEXCOORD0;      // xy base, zw detail
    float4 bumpMaskUv : TEXCOORD1;        // xy the second normal map, zw envmap mask or the normal map of the bump mask
    float4 lightmapUv12 : TEXCOORD2;      // xy first lightmap, zw second
    float2 lightmapUv3 : TEXCOORD3;
    float4 worldPosProjZ : TEXCOORD4;
    float4 normalBlend : TEXCOORD5;       // xyz world normal, w the vertex alpha that blends the two textures
    float3 tangentS : TEXCOORD6;
    float3 tangentT : TEXCOORD7;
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
#if TANGENTSPACE
    o.tangentS = mul(v.tangentS, (float3x3)g_object.world);
    o.tangentT = mul(v.tangentT, (float3x3)g_object.world);
#else
    o.tangentS = 0;
    o.tangentT = 0;
#endif

    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);
    o.bumpMaskUv.xy = TransformTexCoord(v.baseUv, g_material.bumpTransform);
    o.bumpMaskUv.zw = TransformTexCoord(v.baseUv, g_material.envmapMaskTransform);

#if BUMPMAP && DIFFUSEBUMPMAP
    o.lightmapUv12.xy = v.lightmapUv + v.lightmapOffset;
    float2 lightmapUv2 = o.lightmapUv12.xy + v.lightmapOffset;
    o.lightmapUv3 = lightmapUv2 + v.lightmapOffset;
    o.lightmapUv12.zw = float2(lightmapUv2.y, lightmapUv2.x);   // reversed, as the stock shader
#else
    o.lightmapUv12 = float4(v.lightmapUv, 0, 0);
    o.lightmapUv3 = 0;
#endif

    // The stock fast path takes the vertex colour as it is; the other path multiplies
    // its alpha by the material alpha (unless that alpha is the texture blend factor).
    float modulationAlpha = g_material.common.tint.a;
    bool fastPath = g_material.vertexState.x != 0;
#if VERTEXCOLOR
    if (fastPath)
        o.vertexColor = v.color;
    else
    {
#if BLENDFACTOR
        o.vertexColor = float4(v.color.rgb, modulationAlpha);
#else
        o.vertexColor = float4(v.color.rgb, v.color.a * modulationAlpha);
#endif
    }
#else
    o.vertexColor = float4(1, 1, 1, modulationAlpha);
#endif
#if BLENDFACTOR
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
    float4 baseColor2 = 0;
#if BASETEXTURE2
    baseColor2 = g_baseTexture2.Sample(g_baseSampler2, i.baseDetailUv.xy);
#endif

    // The first normal map is read at the base coordinates. Without BUMPMAP, NORMALMAPALPHAENVMAPMASK
    // still reads it for its alpha and uses the unsigned texel as it comes, as the stock shader does.
    float4 vNormal = float4(0, 0, 1, 1);
#if BUMPMAP || NORMALMAPALPHAENVMAPMASK
    vNormal = g_bumpmap.Sample(g_bumpSampler, i.baseDetailUv.xy);
#endif
#if BUMPMAP == 1
    vNormal.xyz = vNormal.xyz * 2.0f - 1.0f;
#endif

    float3 lightmapColor1 = 1.0f;
    float3 lightmapColor2 = 1.0f;
    float3 lightmapColor3 = 1.0f;
#if BUMPMAP && DIFFUSEBUMPMAP
    lightmapColor1 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.xy).rgb;
    lightmapColor2 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.wz).rgb;   // reversed order
    lightmapColor3 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv3).rgb;
#else
    lightmapColor1 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.xy).rgb;
#endif

#if DETAILTEXTURE
    float4 detailColor = float4(g_material.detailTintBlend.rgb, 1.0f) * g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
#endif

    float blendedAlpha = baseColor.a;
    float blendFactor = i.normalBlend.w;
#if BASETEXTURE2
    baseColor.rgb = lerp(baseColor, baseColor2.rgb, blendFactor);
    blendedAlpha = lerp(baseColor.a, baseColor2.a, blendFactor);
#endif

    float3 specularFactor = 1.0f;
#if BUMPMAP
    if (g_material.bumpState.x != 0)
        vNormal.a = 0.0f;
#if BUMPMAP2
    {
#if BUMPMASK
        float2 bump2Uv = i.bumpMaskUv.zw;
#else
        float2 bump2Uv = i.bumpMaskUv.xy;
#endif
        float4 vNormal2 = g_bumpmap2.Sample(g_bump2Sampler, bump2Uv);
#if BUMPMAP != 2
        vNormal2 = float4(vNormal2.xyz * 2.0f - 1.0f, vNormal2.a);
#endif
        if (g_material.bumpState.y != 0)
            vNormal2.a = 0.0f;
#if BUMPMASK
        float4 bump1Texel = g_bumpmap.Sample(g_bumpSampler, i.bumpMaskUv.xy);
        float3 vNormal1 = bump1Texel.xyz * 2.0f - 1.0f;
        vNormal.xyz = normalize(vNormal1 + vNormal2.xyz);

        float4 maskTexel = g_bumpMask.Sample(g_bumpMaskSampler, i.baseDetailUv.xy);
        float4 vNormalMask = float4(maskTexel.xyz * 2.0f - 1.0f, maskTexel.a);
        vNormal.xyz = lerp(vNormalMask.xyz, vNormal.xyz, vNormalMask.a);
        specularFactor = vNormalMask.a;
#else
        vNormal.xyz = lerp(vNormal.xyz, vNormal2.xyz, blendFactor);
#endif
    }
#endif
#endif
#if NORMALMAPALPHAENVMAPMASK
    specularFactor *= vNormal.a;
#endif

#if ENVMAPMASK
    specularFactor *= g_envmapMask.Sample(g_envmapMaskSampler, i.bumpMaskUv.zw).xyz;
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
    float3 diffuseLighting;
#if BUMPMAP && DIFFUSEBUMPMAP
#if BUMPMAP == 2
    diffuseLighting = vNormal.x * lightmapColor1 + vNormal.y * lightmapColor2 + vNormal.z * lightmapColor3;
    diffuseLighting *= lightmapTint;
    // The reflection below needs a normal, which the self-shadowed bump map does not hold.
    vNormal.xyz = normalize(bumpBasis[0] * vNormal.x + bumpBasis[1] * vNormal.y + bumpBasis[2] * vNormal.z);
#else
    float3 dp;
    dp.x = saturate(dot(vNormal.xyz, bumpBasis[0]));
    dp.y = saturate(dot(vNormal.xyz, bumpBasis[1]));
    dp.z = saturate(dot(vNormal.xyz, bumpBasis[2]));
    dp *= dp;
#if DETAIL_BLEND_MODE == TCOMBINE_SSBUMP_BUMP
    dp *= 2 * detailColor.xyz;
#endif
    diffuseLighting = dp.x * lightmapColor1 + dp.y * lightmapColor2 + dp.z * lightmapColor3;
    float sum = dot(dp, float3(1.0f, 1.0f, 1.0f));
    diffuseLighting *= lightmapTint / sum;
#endif
#else
    diffuseLighting = lightmapColor1 * lightmapTint;
#endif

#if WARPLIGHTING
    float lightLength = 0.5f * length(diffuseLighting);
    diffuseLighting *= 2.0f * g_lightWarp.Sample(g_lightWarpSampler, float2(lightLength, 0)).xyz;
#endif

    float3 diffuseComponent = albedo.rgb * diffuseLighting;

#if SELFILLUM
    float3 selfIllumComponent = g_material.selfIllumTint.rgb * albedo.rgb;
    diffuseComponent = lerp(diffuseComponent, selfIllumComponent, baseColor.a);
#endif

    float3 specularLighting = 0;
#if CUBEMAP
    {
#if TANGENTSPACE
        float3 worldNormal = vNormal.x * i.tangentS + vNormal.y * i.tangentT + vNormal.z * i.normalBlend.xyz;
#else
        float3 worldNormal = i.normalBlend.xyz;
#endif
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
    if (g_material.common.alphaParams.w != 0.0f)
        clip(output.a - g_material.common.alphaParams.x);
    return output;
}
