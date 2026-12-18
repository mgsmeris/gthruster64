// VertexLitGeneric with phong and rim light: port of skin_vs20.fxc and skin_ps20b.fxc without the
// morph targets (the wrinkle weight of a flexed model arrives as a vertex attribute). Every player and NPC model with phong uses this shader.
// The vertex shader passes the tangent space and the per-light attenuation; the pixel shader lights
// with up to four lights, the ambient cube, a phong highlight and an optional rim light.
//
// Static combos (compile-time defines): SKINNING, CUBEMAP, SELFILLUM, SELFILLUMFRESNEL, LIGHTWARPTEXTURE,
// PHONGWARPTEXTURE, DETAILTEXTURE, RIMLIGHT, FASTPATH_NOBUMP,
// PHONG_USE_EXPONENT_FACTOR, WRINKLEMAP, FLASHLIGHT (the flashlight alone lights the model, with its own phong highlight). The detail blend mode, $blendtintbybasealpha and the alpha test are material
// constants, which keeps the number of shaders down.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"
#if FLASHLIGHT
#include "g64_flashlight.hlsli"
#endif

ConstantBuffer<GenericSkinMaterial> g_material : register(b2);

Texture2D<float4> g_baseTexture : register(t0);
Texture2D<float4> g_specularWarp : register(t1);
Texture2D<float4> g_diffuseWarp : register(t2);
Texture2D<float4> g_normalMap : register(t3);
Texture2D<float4> g_specularExponent : register(t7);
#if WRINKLEMAP
Texture2D<float4> g_wrinkle : register(t4);
Texture2D<float4> g_stretch : register(t5);
Texture2D<float4> g_normalWrinkle : register(t6);
Texture2D<float4> g_normalStretch : register(t11);
#endif
TextureCube<float4> g_envmap : register(t8);
Texture2D<float4> g_detail : register(t13);
Texture2D<float4> g_selfIllumMask : register(t14);
SamplerState g_baseSampler : register(s0);
SamplerState g_specularWarpSampler : register(s1);
SamplerState g_diffuseWarpSampler : register(s2);
SamplerState g_normalMapSampler : register(s3);
SamplerState g_specularExponentSampler : register(s7);
#if WRINKLEMAP
SamplerState g_wrinkleSampler : register(s4);
SamplerState g_stretchSampler : register(s5);
SamplerState g_normalWrinkleSampler : register(s6);
SamplerState g_normalStretchSampler : register(s11);
#endif
SamplerState g_envmapSampler : register(s8);
SamplerState g_detailSampler : register(s13);
SamplerState g_selfIllumMaskSampler : register(s14);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
#if WRINKLEMAP
    float wrinkleWeight : TEXCOORD3;      // the flexed wrinkle: negative compresses, positive stretches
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
    float4 lightAtten : TEXCOORD1;       // the attenuation of each of the four lights
    float3 worldVertToEye : TEXCOORD2;
    float3 tangentSpaceRow0 : TEXCOORD3; // the rows of the matrix that turns a tangent space vector into world space:
    float3 tangentSpaceRow1 : TEXCOORD4; // (tangent, binormal, normal) of each world axis
    float3 tangentSpaceRow2 : TEXCOORD5;
    float4 worldPosProjZ : TEXCOORD6;
#if WRINKLEMAP
    float wrinkleWeight : TEXCOORD7;
#endif
#if FLASHLIGHT
    float2 projPosXy : TEXCOORD8;
#endif
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos, worldNormal, worldTangentS;
#if SKINNING
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, v.boneWeights, v.boneIndices, worldPos, worldNormal, worldTangentS);
#else
    SkinPositionNormalAndTangent(v.position, v.normal, v.tangentS, 0, 0, worldPos, worldNormal, worldTangentS);
#endif
    // SkinPositionNormalAndTangentSpace: the binormal is the cross product of the skinned vectors,
    // signed like the model's stored one.
    const float binormalSign = dot(cross(v.normal, v.tangentS), v.tangentT) < 0.0f ? -1.0f : 1.0f;
    float3 worldTangentT = normalize(cross(worldNormal, worldTangentS) * binormalSign);
    worldNormal = normalize(worldNormal);
    worldTangentS = normalize(worldTangentS);

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);
#if FLASHLIGHT
    o.projPosXy = projPos.xy;
#endif
    o.worldVertToEye = g_frame.eyePosWaterZ.xyz - worldPos;

    float atten[4] = { 0, 0, 0, 0 };
    for (uint i = 0; i < min(g_lighting.lightState.x, G64_MAX_LIGHTS); i++)
        atten[i] = VertexAtten(worldPos, g_lighting.lights[i]);
    o.lightAtten = float4(atten[0], atten[1], atten[2], atten[3]);

    o.baseDetailUv.xy = TransformTexCoord(v.baseUv, g_material.baseTransform);
    o.baseDetailUv.zw = TransformTexCoord(v.baseUv, g_material.detailTransform);

#if WRINKLEMAP
    o.wrinkleWeight = v.wrinkleWeight;
#endif
    o.tangentSpaceRow0 = float3(worldTangentS.x, worldTangentT.x, worldNormal.x);
    o.tangentSpaceRow1 = float3(worldTangentS.y, worldTangentT.y, worldNormal.y);
    o.tangentSpaceRow2 = float3(worldTangentS.z, worldTangentT.z, worldNormal.z);
    return o;
}

// The stock shaders compile pow to exp(y * log(x)), where Direct3D 9 defines 0 * infinity as 0: a zero
// exponent gives 1 even for a zero base.
float PowDirect3D9(float x, float y) { return y == 0.0f ? 1.0f : pow(x, y); }

// common_vertexlitgeneric_dx9.h Fresnel with ranges, and Fresnel4
float FresnelRanges(float3 normal, float3 eyeDir, float3 ranges)
{
    float f = saturate(1 - dot(normal, eyeDir));
    f = f * f - 0.5f;
    return ranges.y + (f >= 0.0f ? ranges.z : ranges.x) * f;
}

float Fresnel4(float3 normal, float3 eyeDir)
{
    float fresnel = saturate(1 - dot(normal, eyeDir));
    fresnel = fresnel * fresnel;
    return fresnel * fresnel;
}

// common_vertexlitgeneric_dx9.h DiffuseTerm with the half-Lambert factor the skin shader always uses
float3 DiffuseTerm(float3 worldNormal, float3 lightDir)
{
#if LIGHTWARPTEXTURE
    float result = DiffuseFactor(dot(worldNormal, lightDir), true, true);
    // The stock tex1D on a scalar reads it into both coordinates; real warp textures are one pixel high.
    return 2.0f * g_diffuseWarp.Sample(g_diffuseWarpSampler, float2(result, result)).rgb;
#else
    return DiffuseFactor(dot(worldNormal, lightDir), true, false);
#endif
}

// common_vertexlitgeneric_dx9.h PixelShaderDoLightingLinear with the ambient cube and without the static light
float3 PixelLighting(float3 worldPos, float3 worldNormal, float4 lightAtten)
{
    float3 linearColor = 0;
    if (g_lighting.lightState.y != 0)
        linearColor += PixelAmbientLight(worldNormal);
    for (uint i = 0; i < min(g_lighting.lightState.x, G64_MAX_LIGHTS); i++)
    {
        LightInfo light = g_lighting.lights[i];
        float3 lightDir = normalize(PixelLightPosition(light) - worldPos);
        linearColor += light.color.rgb * lightAtten[i] * DiffuseTerm(worldNormal, lightDir);
    }
    return linearColor;
}

// common_vertexlitgeneric_dx9.h SpecularAndRimTerms and PixelShaderDoSpecularLighting: the sum over the lights
void SpecularLighting(float3 worldPos, float3 worldNormal, float specularExponent, float3 eyeDir, float4 lightAtten, float fresnel,
                      out float3 specularLighting, out float3 rimLighting)
{
    specularLighting = 0;
    rimLighting = 0;
    float3 reflectVect = 2 * worldNormal * dot(worldNormal, eyeDir) - eyeDir;
    for (uint i = 0; i < min(g_lighting.lightState.x, G64_MAX_LIGHTS); i++)
    {
        LightInfo light = g_lighting.lights[i];
        float3 lightDir = normalize(PixelLightPosition(light) - worldPos);
        float3 color = light.color.rgb * lightAtten[i];

        float lDotR = saturate(dot(reflectVect, lightDir));
        float3 specular = PowDirect3D9(lDotR, specularExponent);
#if PHONGWARPTEXTURE
        specular *= g_specularWarp.Sample(g_specularWarpSampler, float2(specular.x, fresnel)).rgb;
#endif
        float nDotL = saturate(dot(worldNormal, lightDir));
        specularLighting += specular * nDotL * color;
#if RIMLIGHT
        rimLighting += PowDirect3D9(lDotR, g_material.specularTintRimExponent.w) * nDotL * color;
#endif
    }
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    float3 worldPos = i.worldPosProjZ.xyz;
    float projZ = i.worldPosProjZ.w;

#if WRINKLEMAP
    float wrinkleAmount = saturate(-i.wrinkleWeight);
    float stretchAmount = saturate(i.wrinkleWeight);
    float textureAmount = 1.0f - wrinkleAmount - stretchAmount;
#endif
    float4 baseColor = g_baseTexture.Sample(g_baseSampler, i.baseDetailUv.xy);
#if WRINKLEMAP
    // The blend leaves the alpha channel to the base texture.
    baseColor.rgb = textureAmount * baseColor.rgb + wrinkleAmount * g_wrinkle.Sample(g_wrinkleSampler, i.baseDetailUv.xy).rgb +
                    stretchAmount * g_stretch.Sample(g_stretchSampler, i.baseDetailUv.xy).rgb;
#endif
#if DETAILTEXTURE
    float4 detailColor = g_detail.Sample(g_detailSampler, i.baseDetailUv.zw);
    baseColor = TextureCombine(baseColor, detailColor, (int)g_material.specularExponent.y, g_material.selfIllumTintDetailBlend.w);
#endif

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, g_frame.eyePosWaterZ.z, worldPos.z, projZ);

    float3 eyeDir = normalize(i.worldVertToEye);
    float3 rimAmbientCubeColor = g_lighting.lightState.y != 0 ? PixelAmbientLight(eyeDir) : float3(0, 0, 0);

    float4 normalTexel = g_normalMap.Sample(g_normalMapSampler, i.baseDetailUv.xy);
#if WRINKLEMAP
    normalTexel = textureAmount * normalTexel + wrinkleAmount * g_normalWrinkle.Sample(g_normalWrinkleSampler, i.baseDetailUv.xy) +
                  stretchAmount * g_normalStretch.Sample(g_normalStretchSampler, i.baseDetailUv.xy);
#endif
#if FASTPATH_NOBUMP
    float3 tangentSpaceNormal = float3(0, 0, 1);
    float specularMask = baseColor.a;
#else
    float3 tangentSpaceNormal = lerp(2.0f * normalTexel.xyz - 1.0f, float3(0, 0, 1), g_material.shaderControls.x);
    float specularMask = lerp(normalTexel.a, baseColor.a, g_material.shaderControls.x);
#endif
    float3 worldSpaceNormal = normalize(float3(dot(i.tangentSpaceRow0, tangentSpaceNormal), dot(i.tangentSpaceRow1, tangentSpaceNormal),
                                               dot(i.tangentSpaceRow2, tangentSpaceNormal)));

    float fresnelRanges = FresnelRanges(worldSpaceNormal, eyeDir, g_material.fresnelRangesSpecularBoost.xyz);
    float rimFresnel = Fresnel4(worldSpaceNormal, eyeDir);
    float3 reflectVect = 2 * worldSpaceNormal * dot(worldSpaceNormal, eyeDir) - eyeDir;

    float3 envMapColor = 0;
#if CUBEMAP && !FLASHLIGHT
    {
#if SELFILLUMFRESNEL
        // This matches the version 2.0 of the stock vertexlitgeneric.
        float envMapMask = lerp(baseColor.a, g_material.shaderControls.w, g_material.envmapTintMaskControl.w);
#else
        float envMapMask = lerp(baseColor.a, specularMask, g_material.envmapTintMaskControl.w);
#endif
        envMapColor = g_frame.lightScale.z * lerp(1, fresnelRanges, g_material.envmapFresnelSelfIllumMask.x) *
                      lerp(envMapMask, 1 - envMapMask, g_material.shaderControls.w) * g_envmap.Sample(g_envmapSampler, reflectVect).rgb *
                      g_material.envmapTintMaskControl.rgb;
    }
#endif

    float3 specularTint = 1;
    float rimMask = 0;
    float specularExponent;
#if FASTPATH_NOBUMP
    specularExponent = max(g_material.specularExponent.x, 0);
#else
    float4 specularExponentMap = g_specularExponent.Sample(g_specularExponentSampler, i.baseDetailUv.xy);
    rimMask = lerp(1.0f, specularExponentMap.a, g_material.rimControl.x);
#if PHONG_USE_EXPONENT_FACTOR
    specularExponent = 1.0f + g_material.specularExponent.x * specularExponentMap.r;
#else
    specularExponent = g_material.specularExponent.x >= 0.0f ? g_material.specularExponent.x : 1.0f + 149.0f * specularExponentMap.r;
#endif
    specularTint = lerp(float3(1, 1, 1), baseColor.rgb, specularExponentMap.g);
    specularTint = g_material.specularTintRimExponent.x >= 0.0f ? g_material.specularTintRimExponent.xyz : specularTint;
#endif

    float3 diffuseLighting, specularLighting, rimLighting = 0;
#if FLASHLIGHT
    {
        // common_flashlight_fxc.h DoSpecularFlashlight: the flashlight's diffuse term, and its highlight masked by it.
        float3 toLight, flashlightColor;
        float attenuation, endFalloffFactor;
        float4 flashlightSpacePosition = mul(float4(worldPos, 1.0f), g_flashlight.worldToTexture);
        // The noise texel comes from the position divided by the linear depth, not by w, as in the stock shader.
        FlashlightLight(worldPos, flashlightSpacePosition, i.projPosXy / projZ, toLight, attenuation, flashlightColor, endFalloffFactor);
        diffuseLighting = attenuation;
        diffuseLighting *= saturate(dot(toLight, worldSpaceNormal) + g_flashlight.color.w);
        diffuseLighting *= flashlightColor;
        diffuseLighting *= endFalloffFactor;

        float3 reflection = 2 * worldSpaceNormal * dot(worldSpaceNormal, eyeDir) - eyeDir;
        float3 specular = PowDirect3D9(saturate(dot(reflection, toLight)), specularExponent);
#if PHONGWARPTEXTURE
        specular *= g_specularWarp.Sample(g_specularWarpSampler, float2(specular.x, fresnelRanges)).rgb;
#endif
        specularLighting = diffuseLighting * specular;
    }
#else
    diffuseLighting = PixelLighting(worldPos, worldSpaceNormal, i.lightAtten);
    SpecularLighting(worldPos, worldSpaceNormal, specularExponent, eyeDir, i.lightAtten, fresnelRanges, specularLighting, rimLighting);
#endif

    // The specular warp already holds the fresnel; otherwise modulate by it.
#if !PHONGWARPTEXTURE
    specularMask *= fresnelRanges;
#endif
    specularLighting *= specularMask * g_material.fresnelRangesSpecularBoost.w;

    float3 albedo = baseColor.rgb;
    const bool blendTint = g_material.shaderControls.y != 0.0f;
    if (blendTint)
    {
        float3 tintedColor = albedo * g_material.common.tint.rgb;
        tintedColor = lerp(tintedColor, g_material.common.tint.rgb, g_material.shaderControls.z);
        albedo = lerp(albedo, tintedColor, baseColor.a);
    }
    else
    {
        albedo = albedo * g_material.common.tint.rgb;
    }

    float3 diffuseComponent = albedo * diffuseLighting;
#if SELFILLUM
    {
#if SELFILLUMFRESNEL
        // The fresnel term uses the vertex normal, not the one of the normal map.
        float3 vertexNormal = normalize(float3(i.tangentSpaceRow0.z, i.tangentSpaceRow1.z, i.tangentSpaceRow2.z));
        float selfIllumFresnel = pow(saturate(dot(vertexNormal, eyeDir)), g_material.selfIllumFresnel.z) * g_material.selfIllumFresnel.x +
                                 g_material.selfIllumFresnel.y;
        diffuseComponent = lerp(diffuseComponent, g_material.selfIllumTintDetailBlend.rgb * albedo * g_material.selfIllumFresnel.w,
                                baseColor.a * saturate(selfIllumFresnel));
#else
        float3 selfIllumMask = g_selfIllumMask.Sample(g_selfIllumMaskSampler, i.baseDetailUv.xy).rgb;
        selfIllumMask = lerp(baseColor.aaa, selfIllumMask, g_material.envmapFresnelSelfIllumMask.w);
        diffuseComponent = lerp(diffuseComponent, g_material.selfIllumTintDetailBlend.rgb * albedo, selfIllumMask);
#endif
        diffuseComponent = max(0.0f, diffuseComponent);
    }
#endif
#if DETAILTEXTURE
    diffuseComponent = TextureCombinePostLighting(diffuseComponent, detailColor, (int)g_material.specularExponent.y, g_material.selfIllumTintDetailBlend.w);
#endif

#if RIMLIGHT && !FLASHLIGHT
    {
        float rimMultiply = rimMask * rimFresnel;
        rimLighting *= rimMultiply;
        // The rim folds into the specular term by the maximum, so the light is not added twice.
        specularLighting = max(specularLighting, rimLighting);
        specularLighting += (rimAmbientCubeColor * g_material.rimControl.y) * saturate(rimMultiply * worldSpaceNormal.z);
    }
#endif

    float3 result = specularLighting * specularTint + envMapColor + diffuseComponent;

    float alpha = g_material.common.tint.a;
#if !SELFILLUM
    if (!blendTint)
        alpha = lerp(baseColor.a * alpha, alpha, g_material.shaderControls.x);
#endif
    alpha = lerp(alpha, fogFactor, (float)(g_object.drawState.z * fogType));

    float4 output;
    output.rgb = BlendPixelFog(result * g_frame.lightScale.x, fogFactor, fogType);
    output.a = lerp(alpha, DepthToDestAlpha(projZ), (float)g_object.drawState.y);
    if (g_material.common.alphaParams.w != 0.0f)
        clip(output.a - g_material.common.alphaParams.x);
    return output;
}
