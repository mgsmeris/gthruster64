// Water, the pass with reflection and refraction: port of Water_vs20.fxc, water_ps2x.fxc and water_ps2x_helper.h.
//
// Static combos (compile-time defines): BASETEXTURE, MULTITEXTURE, REFLECT, REFRACT, ABOVEWATER, BLURRY_REFRACT.
// A pass without REFRACT is reflection over a lightmapped base texture (BASETEXTURE); the stock shader reads the unbound
// refraction sampler there for values that its result never uses, so this port does not sample it.
// The stock normal map compression combo (NORMAL_DECODE_MODE) is not ported: normal maps arrive as plain RGB.
// The HDR integer reflection scale (4) is not ported either, g64render has no integer HDR.
// The pass writes linear values into an sRGB target; the fog type and the destination alpha depth arrive per draw.
//========= Copyright Valve Corporation, All rights reserved. ============//
#include "g64_common.hlsli"

ConstantBuffer<WaterMaterial> g_material : register(b2);

Texture2D<float4> g_refractTexture : register(t0);
Texture2D<float4> g_baseTexture : register(t1);
Texture2D<float4> g_reflectTexture : register(t2);
Texture2D<float4> g_lightmap : register(t3);
Texture2D<float4> g_normalMap : register(t4);
SamplerState g_refractSampler : register(s0);
SamplerState g_baseSampler : register(s1);
SamplerState g_reflectSampler : register(s2);
SamplerState g_lightmapSampler : register(s3);
SamplerState g_normalSampler : register(s4);

// The stock blurry refraction offsets (water_ps2x_helper.h): a 5x5 box in texture space.
static const float2 BlurStepX = float2(0.005f, 0.0f);
static const float2 BlurStepY = float2(0.0f, 0.005f);

struct VsInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 baseUv : TEXCOORD0;
#if BASETEXTURE
    float2 lightmapUv : TEXCOORD1;
    float2 lightmapOffset : TEXCOORD2;
#endif
    float3 tangentS : TANGENT;
    float3 tangentT : BINORMAL;
};

struct VsOutput
{
    float4 position : SV_Position;
    float2 bumpUv : TEXCOORD0;
    float3 tangentEye : TEXCOORD1;
    float4 reflectXyRefractYx : TEXCOORD2;
    float projW : TEXCOORD3;
    float projZ : TEXCOORD4;
#if MULTITEXTURE
    float4 extraBumpUv : TEXCOORD5;
#endif
#if BASETEXTURE
    float4 lightmapUv12 : TEXCOORD6;
    float2 lightmapUv3 : TEXCOORD7;
#endif
};

[RootSignature(G64_ROOT_SIGNATURE)]
VsOutput VSMain(VsInput v)
{
    VsOutput o;
    float3 worldPos = mul(float4(v.position, 1), g_object.world).xyz;
    float4 projPos = mul(float4(worldPos, 1), g_frame.viewProj);
    o.position = projPos;
    o.projW = projPos.w;
    o.projZ = projPos.z;

    // Where the projected position lands in the reflection target and (flipped in y) in the refraction target.
    float2 reflectPos = (projPos.xy + projPos.w) * 0.5f;
    float2 refractPos = (float2(projPos.x, -projPos.y) + projPos.w) * 0.5f;
    o.reflectXyRefractYx = float4(reflectPos.x, reflectPos.y, refractPos.y, refractPos.x);

    // The stock shader takes the eye vector into the tangent space with the object-space basis.
    float3 worldEye = g_frame.eyePosWaterZ.xyz - worldPos;
    o.tangentEye = float3(dot(worldEye, v.tangentS), dot(worldEye, v.tangentT), dot(worldEye, v.normal));

    o.bumpUv = TransformTexCoord(v.baseUv, g_material.bumpTransform);
#if MULTITEXTURE
    // Two more copies of the normal map, rotated by 45 degrees and scaled, scrolling at the rate of the material.
    float4 scrollOffsets = g_frame.time.x * g_material.scroll;
    float f45x = v.baseUv.x + v.baseUv.y;
    float f45y = v.baseUv.y - v.baseUv.x;
    o.extraBumpUv = float4(f45x * 0.1f + scrollOffsets.x, f45y * 0.1f + scrollOffsets.y,
                           v.baseUv.y * 0.45f + scrollOffsets.z, v.baseUv.x * 0.45f + scrollOffsets.w);
#endif
#if BASETEXTURE
    o.lightmapUv12.xy = v.lightmapUv + v.lightmapOffset;
    float2 lightmapUv2 = o.lightmapUv12.xy + v.lightmapOffset;
    o.lightmapUv3 = lightmapUv2 + v.lightmapOffset;
    o.lightmapUv12.zw = float2(lightmapUv2.y, lightmapUv2.x);   // reversed, as the stock shader
#endif
    return o;
}

[RootSignature(G64_ROOT_SIGNATURE)]
float4 PSMain(VsOutput i) : SV_Target0
{
#if MULTITEXTURE
    float4 normal = g_normalMap.Sample(g_normalSampler, i.bumpUv);
    float4 normal1 = g_normalMap.Sample(g_normalSampler, i.extraBumpUv.xy);
    float4 normal2 = g_normalMap.Sample(g_normalSampler, i.extraBumpUv.zw);
    normal = 0.33f * (normal + normal1 + normal2);
    normal.xyz = 2.0f * normal.xyz - 1.0f;
#else
    float4 normal = g_normalMap.Sample(g_normalSampler, i.bumpUv);
    normal.xyz = normal.xyz * 2.0f - 1.0f;
#endif

    float ooW = 1.0f / i.projW;
    float2 unwarpedRefractUv = i.reflectXyRefractYx.wz * ooW;

#if ABOVEWATER && REFRACT
    float waterFogDepth = g_refractTexture.Sample(g_refractSampler, unwarpedRefractUv).a;
#else
    // Looking out from under the water the alpha channel holds no depth: take the farthest value.
    float waterFogDepth = 1.0f;
#endif
    float4 reflectRefractScale = float4(g_material.scales.xx, g_material.scales.yy);
#if !BASETEXTURE && !BLURRY_REFRACT
    reflectRefractScale *= waterFogDepth;
#endif

    // The dependent coordinates, reflection in xy and refraction in wz: the normal bends the projected lookup.
    float4 normalXyYx = float4(normal.x, normal.y, normal.y, normal.x);
    float4 dependentUv = normalXyYx * normal.a * reflectRefractScale + i.reflectXyRefractYx * ooW;
    float2 reflectUv = dependentUv.xy;
    float2 refractUv = dependentUv.wz;

    float4 reflectColor = g_reflectTexture.Sample(g_reflectSampler, reflectUv);
    reflectColor *= g_material.reflectTint;
#if REFRACT
#if BLURRY_REFRACT
    float4 refractColor = 0;
    [unroll] for (int ix = -2; ix <= 2; ix++)
        [unroll] for (int iy = -2; iy <= 2; iy++)
            refractColor += g_refractTexture.Sample(g_refractSampler, refractUv + ix * BlurStepX + iy * BlurStepY);
    refractColor *= 1.0f / 25.0f;
    refractColor *= g_material.refractTint;
#else
    float4 refractColor = g_refractTexture.Sample(g_refractSampler, refractUv);
#endif
#if ABOVEWATER
    waterFogDepth = refractColor.a;
#endif
#else
    float4 refractColor = 0;
#endif

    float3 eyeVector = normalize(i.tangentEye);
    float nDotV = saturate(dot(eyeVector, normal.xyz));
    float fresnel = pow(1.0f - nDotV, 5.0f);
#if !BASETEXTURE
    // Fresnel 1 means full reflection: none where the water is shallow.
    fresnel *= saturate((waterFogDepth - 0.05f) * 20.0f);
#endif

    // The refraction fades into the fog colour with the depth of the water.
    float3 fogColor = g_material.fogColor.rgb * g_frame.lightScale.x;
#if ABOVEWATER
    refractColor.rgb = lerp(refractColor.rgb, fogColor, saturate(waterFogDepth - 0.05f));
#else
    float waterFogFactor = saturate((i.projZ - g_material.scales.z) / g_material.scales.w);
    refractColor.rgb = lerp(refractColor.rgb, fogColor, waterFogFactor);
#endif

#if BASETEXTURE
    float4 baseSample = g_baseTexture.Sample(g_baseSampler, i.bumpUv);
    float3 lightmapColor1 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.xy).rgb;
    float3 lightmapColor2 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv12.wz).rgb;   // reversed order
    float3 lightmapColor3 = g_lightmap.Sample(g_lightmapSampler, i.lightmapUv3).rgb;
    float3 dp;
    dp.x = saturate(dot(normal.xyz, bumpBasis[0]));
    dp.y = saturate(dot(normal.xyz, bumpBasis[1]));
    dp.z = saturate(dot(normal.xyz, bumpBasis[2]));
    dp *= dp;
    float3 diffuseLighting = dp.x * lightmapColor1 + dp.y * lightmapColor2 + dp.z * lightmapColor3;
    float sum = dot(dp, float3(1.0f, 1.0f, 1.0f));
    diffuseLighting *= g_frame.lightScale.y / sum;
    float3 diffuseComponent = baseSample.rgb * diffuseLighting;
#endif

    float3 color;
#if REFLECT && REFRACT
    color = lerp(refractColor.rgb, reflectColor.rgb, fresnel);
#elif REFLECT
#if BASETEXTURE
    color = diffuseComponent + reflectColor.rgb * fresnel * baseSample.a;
#else
    color = reflectColor.rgb;
#endif
#else
    color = refractColor.rgb;
#endif

    // Only the range fog applies: the stock shader computes no fog factor for the height fog (a draw under water).
    uint fogType = g_object.drawState.x;
    float fogFactor = fogType == G64_FOG_RANGE ? RangeFogFactor(i.projZ, g_frame.fogParams.x, g_frame.fogParams.z, g_frame.fogParams.w) : 0.0f;

    float4 result;
    result.rgb = BlendPixelFog(color, fogFactor, fogType);
    result.a = g_object.drawState.y != 0 ? DepthToDestAlpha(i.projZ) : 1.0f;
    return result;
}
