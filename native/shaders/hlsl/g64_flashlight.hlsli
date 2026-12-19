// The flashlight of a flashlight pass: ports of DoFlashlight and of the flashlight's shadow filter in the
// stock common_flashlight_fxc.h. The shadow filter is the stock "ATI_NOPCF" one (eight taps of a Poisson
// disc, rotated per pixel by the noise map, compared against the depth map in the shader): it needs no
// special sampler or depth format, and its result is the same on every adapter.
//========= Copyright Valve Corporation, All rights reserved. ============//
#ifndef G64_FLASHLIGHT_HLSLI
#define G64_FLASHLIGHT_HLSLI

#include "g64_common.hlsli"

ConstantBuffer<FlashlightConstants> g_flashlight : register(b5);
Texture2D<float4> g_flashlightNoise : register(t10);
Texture2D<float4> g_flashlightDepth : register(t12);
Texture2D<float4> g_flashlightCookie : register(t15);
SamplerState g_flashlightNoiseSampler : register(s10);
SamplerState g_flashlightDepthSampler : register(s12);
SamplerState g_flashlightCookieSampler : register(s15);

// common_ps_fxc.h RemapValClamped
float RemapValClamped(float val, float a, float b, float c, float d)
{
    float t = saturate((val - a) / (b - a));
    return c + (d - c) * t;
}

// common_flashlight_fxc.h DoShadowPoisson16Sample, the branch without hardware filtering: the fraction of
// the eight taps whose stored depth is farther than the pixel.
float FlashlightShadow(float3 projCoords, float2 screenPos)
{
    static const float2 poissonOffset[8] = {
        float2(0.3475f, 0.0042f), float2(0.8806f, 0.3430f), float2(-0.0041f, -0.6197f), float2(0.0472f, 0.4964f),
        float2(-0.3730f, 0.0874f), float2(-0.9217f, -0.3177f), float2(-0.6289f, 0.7388f), float2(0.5744f, -0.7741f)
    };
    float4 shadowTweaks = g_flashlight.shadowTweaks;
    float scaleOverMapSize = shadowTweaks.x * 2;
    float2 noiseOffset = shadowTweaks.zw;
    float objDepth = min(projCoords.z, 0.99999f);

    float3 rotationTop = 0;
    float3 rotationBottom = 0;
    rotationTop.xy = g_flashlightNoise.Sample(g_flashlightNoiseSampler, g_flashlight.screenScale.xy * (screenPos * 0.5f + 0.5f) + noiseOffset).xy * 2.0f - 1.0f;
    rotationBottom.xy = float2(-1.0f, 1.0f) * rotationTop.yx;
    rotationTop *= scaleOverMapSize;
    rotationBottom *= scaleOverMapSize;
    rotationTop.z = projCoords.x;
    rotationBottom.z = projCoords.y;

    float4 accum = 0;
    for (int i = 0; i < 2; i++)
    {
        float4 lightDepths;
        for (int k = 0; k < 4; k++)
        {
            float2 offset = poissonOffset[4 * i + k];
            float2 tapUv = float2(dot(rotationTop.xy, offset) + rotationTop.z, dot(rotationBottom.xy, offset) + rotationBottom.z);
            lightDepths[k] = g_flashlightDepth.Sample(g_flashlightDepthSampler, tapUv).x;
        }
        accum += (lightDepths > objDepth.xxxx);
    }
    return dot(accum, float4(0.125f, 0.125f, 0.125f, 0.125f));
}

// The part of common_flashlight_fxc.h DoFlashlight and DoSpecularFlashlight that does not depend on the surface: the
// direction to the light, its attenuation, its colour (cookie, flashlight colour and shadow) and the fade at its far end.
// `screenPos` is the pixel's position in clip space divided by w, which selects the noise texel.
void FlashlightLight(float3 worldPos, float4 flashlightSpacePosition, float2 screenPos,
                     out float3 toLight, out float attenuation, out float3 flashlightColor, out float endFalloffFactor)
{
    float3 projCoords = flashlightSpacePosition.xyz / flashlightSpacePosition.w;
    flashlightColor = g_flashlightCookie.Sample(g_flashlightCookieSampler, projCoords.xy).rgb;
    flashlightColor *= g_flashlight.color.xyz;

    float3 delta = g_flashlight.position.xyz - worldPos;
    toLight = normalize(delta);
    float distSquared = dot(delta, delta);
    float dist = sqrt(distSquared);
    float farZ = g_flashlight.attenuation.w;
    endFalloffFactor = RemapValClamped(dist, farZ, 0.6f * farZ, 0.0f, 1.0f);

    // Attenuation for the light, which also fades the shadow out over distance.
    attenuation = saturate(dot(g_flashlight.attenuation.xyz, float3(1.0f, 1.0f / dist, 1.0f / distSquared)));

    if (g_flashlight.state.x != 0)
    {
        float shadow = FlashlightShadow(projCoords, screenPos);
        float attenuatedShadow = lerp(shadow, 1.0f, g_flashlight.shadowTweaks.y);
        shadow = saturate(lerp(attenuatedShadow, shadow, attenuation));
        flashlightColor *= shadow;
    }
}

// common_flashlight_fxc.h DoFlashlight (the diffuse version).
float3 DoFlashlight(float3 worldPos, float4 flashlightSpacePosition, float3 worldNormal, float2 screenPos, bool hasNormal)
{
    float3 toLight, flashlightColor;
    float attenuation, endFalloffFactor;
    FlashlightLight(worldPos, flashlightSpacePosition, screenPos, toLight, attenuation, flashlightColor, endFalloffFactor);

    float3 diffuseLighting = attenuation;
    float nDotL = hasNormal ? dot(toLight, worldNormal) : 1.0f;
    diffuseLighting *= saturate(nDotL + g_flashlight.color.w);
    diffuseLighting *= flashlightColor;
    diffuseLighting *= endFalloffFactor;
    return diffuseLighting;
}

#endif
