// EyeRefract: port of eye_refract_vs20.fxc and eye_refract_ps2x.fxc (the ps_2_b path) without the flashlight pass and the
// diffuse warp, which stay with the stock renderer's fallback.
//
// Static combos (compile-time defines): RAYTRACESPHERE and SPHERETEXKILLCOMBO (pixel shader), SKINNING, DYNAMIC_LIGHT and
// STATIC_LIGHT_VERTEX (vertex shader). The intro warp and the flex stream are not ported. As in the stock vertex shader the
// baked vertex colour is ignored; the static light flag only adds the ambient cube.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_lighting.hlsli"

ConstantBuffer<EyeRefractMaterial> g_material : register(b2);

Texture2D<float4> g_cornea : register(t0);
Texture2D<float4> g_iris : register(t1);
TextureCube<float4> g_reflection : register(t2);
Texture2D<float4> g_ambientOcclusion : register(t3);
SamplerState g_corneaSampler : register(s0);
SamplerState g_irisSampler : register(s1);
SamplerState g_reflectionSampler : register(s2);
SamplerState g_ambientOcclusionSampler : register(s3);

struct VsInput
{
    float3 position : POSITION;
    float2 baseUv : TEXCOORD0;
#if SKINNING
    float4 boneWeights : BLENDWEIGHT;
    uint4 boneIndices : BLENDINDICES;
#endif
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 ambientOcclusionUv : TEXCOORD0;
    float3 vertexLight : TEXCOORD1;
    float3 tangentViewVector : TEXCOORD2;
    float4 worldPosProjZ : TEXCOORD3;
    float3 worldNormal : TEXCOORD4;
    float3 worldTangent : TEXCOORD5;
    float4 lightAtten : TEXCOORD6;            // the falloff of each of the four lights
    float3 worldBinormal : TEXCOORD7;
};

// The glint damping of eyes: the mean luminance of the model's ambient cube, saturated.
float AverageAmbient()
{
    const float3 luminance = float3(0.3f, 0.59f, 0.11f);
    float sum = 0.0f;
    [unroll] for (int face = 0; face < 6; face++)
        sum += dot(g_lighting.ambientCube[face].rgb, luminance);
    return saturate(sum / 6.0f);
}

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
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
    const bool halfLambert = g_material.eyeScalars.x != 0.0f;

    float3 worldPos, unusedNormal;
#if SKINNING
    SkinPositionAndNormal(v.position, v.position, v.boneWeights, v.boneIndices, worldPos, unusedNormal);
#else
    SkinPositionAndNormal(v.position, v.position, 0, 0, worldPos, unusedNormal);
#endif

    float3 eyeSocketUp = normalize(-g_material.irisV.xyz);
    float3 eyeSocketLeft = normalize(-g_material.irisU.xyz);

    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.worldPosProjZ = float4(worldPos, projPos.z);

    float3 worldNormal = normalize(worldPos - g_material.eyeOrigin.xyz);
    o.worldNormal = worldNormal;
    float3 worldTangent = normalize(cross(eyeSocketUp, worldNormal));
    o.worldTangent = worldTangent;
    float3 worldBinormal = normalize(cross(worldNormal, worldTangent));
    o.worldBinormal = worldBinormal * 0.5f + 0.5f;

    float3 worldViewVector = normalize(worldPos - g_frame.eyePosWaterZ.xyz);
    o.tangentViewVector = normalize(float3(dot(worldViewVector, worldTangent), dot(worldViewVector, worldBinormal), dot(worldViewVector, worldNormal)));

    // A flattened normal makes the vertex lighting of the eyeball less round from left to right.
    float normalDotSide = -dot(worldNormal, eyeSocketLeft) * 0.5f;
    float3 bentNormal = normalize(normalDotSide * eyeSocketLeft + worldNormal);
    o.vertexLight = DoLighting(worldPos, bentNormal, float3(0, 0, 0), staticLight, dynamicLight, halfLambert);

    float atten[4] = { 0, 0, 0, 0 };
    for (uint l = 0; l < min(g_lighting.lightState.x, G64_MAX_LIGHTS); l++)
        atten[l] = VertexAtten(worldPos, g_lighting.lights[l]);
    o.lightAtten = float4(atten[0], atten[1], atten[2], atten[3]);

    o.ambientOcclusionUv = v.baseUv;
    return o;
}

// eye_refract_ps2x.fxc IntersectRaySphere
float IntersectRaySphere(float3 cameraPos, float3 ray, float3 sphereCenter, float sphereRadius)
{
    float3 dst = cameraPos - sphereCenter;
    float b = dot(dst, ray);
    float c = dot(dst, dst) - sphereRadius * sphereRadius;
    float d = b * b - c;
    return d > 0 ? (-b - sqrt(d)) : 0;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
    const float dilation = g_material.scalars.x;
    const float glossiness = g_material.scalars.y;
    const float corneaBumpStrength = g_material.scalars.w;
    const float eyeballRadius = g_material.eyeball.x;
    const float parallaxStrength = g_material.eyeball.y;
    const float averageAmbient = AverageAmbient();
    const uint lightCount = min(g_lighting.lightState.x, G64_MAX_LIGHTS);
    const float3 cameraPosition = g_frame.eyePosWaterZ.xyz;

    float3 worldNormal = i.worldNormal;
    float3 worldTangent = i.worldTangent;
    float3 worldBinormal = i.worldBinormal * 2.0f - 1.0f;
    float3 tangentViewVector = i.tangentViewVector;
    float3 worldPosition = i.worldPosProjZ.xyz;
    float3 worldViewVector = normalize(worldPosition - cameraPosition);

#if RAYTRACESPHERE
    float sphereDistance = IntersectRaySphere(cameraPosition, worldViewVector, g_material.eyeOrigin.xyz, eyeballRadius);
    worldPosition = cameraPosition + worldViewVector * sphereDistance;
    if (sphereDistance == 0)
    {
#if SPHERETEXKILLCOMBO
        discard;
#endif
        worldPosition = g_material.eyeOrigin.xyz + worldNormal * eyeballRadius;
    }
#endif

    float2 corneaUv = float2(dot(g_material.irisU, float4(worldPosition, 1)), dot(g_material.irisV, float4(worldPosition, 1)));
    float2 sphereUv = corneaUv * 0.5f + 0.25f;

    // Hacked parallax mapping on the iris.
    float4 corneaSample = g_cornea.Sample(g_corneaSampler, corneaUv);
    float irisOffset = corneaSample.b;
    float2 parallaxVector = (tangentViewVector.xy * irisOffset * parallaxStrength) / (1.0f - tangentViewVector.z);
    parallaxVector.x = -parallaxVector.x;
    float2 irisUv = sphereUv - parallaxVector;
    float2 corneaNoiseUv = sphereUv + parallaxVector * 0.5f;
    float corneaNoise = g_iris.Sample(g_irisSampler, corneaNoiseUv).a;

    float3 corneaTangentNormal = float3(0, 0, 1);
    corneaTangentNormal.xy = corneaSample.rg - 0.5f;
    corneaTangentNormal.xy *= corneaBumpStrength;
    corneaTangentNormal.xy += corneaNoise * 0.1f;
    corneaTangentNormal = normalize(corneaTangentNormal);
    float3 corneaWorldNormal = normalize(corneaTangentNormal.x * worldTangent + corneaTangentNormal.y * worldBinormal + corneaTangentNormal.z * worldNormal);

    // Dilate the pupil.
    irisUv -= 0.5f;
    float pupilCenterToBorder = saturate(length(irisUv) / 0.2f);
    irisUv *= lerp(1.0f, pupilCenterToBorder, saturate(dilation) * 2.5f - 1.25f);
    irisUv += 0.5f;

    float4 irisColor = g_iris.Sample(g_irisSampler, irisUv);

    // Iris lighting highlights, masked to the iris pixels.
    float3 irisLighting = 0;
    float irisHighlightMask = corneaSample.a;
    float3 irisTangentNormal = corneaTangentNormal;
    irisTangentNormal.xy *= -2.5f;
    float3 specularHighlights = 0;
    for (uint j = 0; j < lightCount; j++)
    {
        LightInfo light = g_lighting.lights[j];
        float3 worldLightVector = normalize(PixelLightPosition(light) - i.worldPosProjZ.xyz);
        float3 tangentLightVector = float3(dot(worldLightVector, worldTangent), dot(worldLightVector, worldBinormal), dot(worldLightVector, worldNormal));

        float3 adjusted = -tangentLightVector;
        adjusted.xy *= -0.5f;
        adjusted.z = max(adjusted.z, 0.5f);
        adjusted = normalize(adjusted);

        float irisFacing = pow(abs(dot(irisTangentNormal, adjusted)), 6.0f) * 0.5f;
        float coneOfDarkness = pow(1.0f - saturate((-tangentLightVector.z - 0.25f) / 0.75f), 4.0f);
        float3 lighting = irisFacing * irisHighlightMask * coneOfDarkness;
        lighting *= i.lightAtten[j] * light.color.rgb;
        irisLighting += lighting;
    }
    irisLighting += saturate(dot(irisTangentNormal, -tangentViewVector)) * averageAmbient * irisHighlightMask * 0.5f;

    float3 ambientOcclusionFromTexture = g_ambientOcclusion.Sample(g_ambientOcclusionSampler, i.ambientOcclusionUv).rgb;
    float3 ambientOcclusion = lerp(g_material.ambientOcclusionColor.rgb, 1.0f, ambientOcclusionFromTexture);
    float3 vertexLight = i.vertexLight * ambientOcclusion;

    float3 corneaReflectionVector = reflect(worldViewVector, corneaWorldNormal);
    float3 reflection = glossiness * g_reflection.Sample(g_reflectionSampler, corneaReflectionVector).rgb;

    for (uint k = 0; k < lightCount; k++)
    {
        LightInfo light = g_lighting.lights[k];
        float3 worldLightVector = normalize(PixelLightPosition(light) - i.worldPosProjZ.xyz);
        specularHighlights += pow(saturate(dot(corneaReflectionVector, worldLightVector)), 128.0f) * i.lightAtten[k] * light.color.rgb;
    }

    float3 result = irisColor.rgb;
    result += corneaNoise * 0.1f;
    result *= vertexLight + irisLighting;
    result += reflection * vertexLight;
    result += specularHighlights;

    uint fogType = g_object.drawState.x;
    float fogFactor = PixelFogFactor(fogType, cameraPosition.z, i.worldPosProjZ.z, i.worldPosProjZ.w);
    return float4(BlendPixelFog(result * g_frame.lightScale.x, fogFactor, fogType), 1.0f);
}
