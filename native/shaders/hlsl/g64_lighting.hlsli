// Model lighting and skinning shared by the vertex-lit shaders: ports of the stock common_vs_fxc.h
// (AmbientLight, VertexAttenInternal, CosineTermInternal, DoLighting, SkinPositionNormalAndTangentSpace)
// and of the pixel-side diffuse terms of common_vertexlitgeneric_dx9.h.
//========= Copyright Valve Corporation, All rights reserved. ============//
#ifndef G64_LIGHTING_HLSLI
#define G64_LIGHTING_HLSLI

#include "g64_common.hlsli"

ConstantBuffer<LightingConstants> g_lighting : register(b3);
ConstantBuffer<BoneConstants> g_bones : register(b4);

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

// common_vs_fxc.h SkinPositionNormalAndTangentSpace: three bones, weights decompressed by the
// renderer. The tangent is transformed like the normal.
void SkinPositionNormalAndTangent(float3 position, float3 normal, float3 tangent, float4 weights, uint4 indices,
                                  out float3 worldPos, out float3 worldNormal, out float3 worldTangent)
{
#if SKINNING
    float3 w = float3(weights.x, weights.y, 1.0f - (weights.x + weights.y));
    float4 rows[3] = { float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0) };
    for (uint b = 0; b < 3; b++)
        for (uint r = 0; r < 3; r++)
            rows[r] += g_bones.bones[indices[b] * 3 + r] * w[b];
    worldPos = float3(dot(float4(position, 1), rows[0]), dot(float4(position, 1), rows[1]), dot(float4(position, 1), rows[2]));
    worldNormal = float3(dot(normal, rows[0].xyz), dot(normal, rows[1].xyz), dot(normal, rows[2].xyz));
    worldTangent = float3(dot(tangent, rows[0].xyz), dot(tangent, rows[1].xyz), dot(tangent, rows[2].xyz));
#else
    worldPos = mul(float4(position, 1), g_object.world).xyz;
    worldNormal = mul(normal, (float3x3)g_object.world);
    worldTangent = mul(tangent, (float3x3)g_object.world);
#endif
}

void SkinPositionAndNormal(float3 position, float3 normal, float4 weights, uint4 indices, out float3 worldPos, out float3 worldNormal)
{
    float3 unusedTangent;
    SkinPositionNormalAndTangent(position, normal, float3(0, 0, 0), weights, indices, worldPos, worldNormal, unusedTangent);
}

// common_vertexlitgeneric_dx9.h PixelShaderAmbientLight
float3 PixelAmbientLight(float3 worldNormal)
{
    float3 nSquared = worldNormal * worldNormal;
    float3 isNegative = select(worldNormal >= 0.0f, 0, nSquared);
    float3 isPositive = select(worldNormal >= 0.0f, nSquared, 0);
    return isPositive.x * g_lighting.ambientCube[0].rgb + isNegative.x * g_lighting.ambientCube[1].rgb +
           isPositive.y * g_lighting.ambientCube[2].rgb + isNegative.y * g_lighting.ambientCube[3].rgb +
           isPositive.z * g_lighting.ambientCube[4].rgb + isNegative.z * g_lighting.ambientCube[5].rgb;
}

// Where the pixel shaders see a light: the engine's pixel light constants put a directional light
// far away along its direction from the model's lighting origin.
float3 PixelLightPosition(LightInfo light)
{
    return light.color.w != 0.0f ? g_lighting.lightingOrigin.xyz - light.dir.xyz * 10000.0f : light.pos.xyz;
}

// common_vertexlitgeneric_dx9.h DiffuseTerm before the optional warp: the Lambert factor, or the
// half-Lambert factor (squared only when no warp texture reshapes it).
float DiffuseFactor(float nDotL, bool halfLambert, bool warped)
{
    if (!halfLambert)
        return saturate(nDotL);
    float result = saturate(nDotL * 0.5f + 0.5f);
    return warped ? result : result * result;
}

#endif