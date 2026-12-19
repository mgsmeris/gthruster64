// Shared HLSL of g64shaders (Shader Model 6, compiled by DXC). The helper functions are ports
// of the stock stdshaders' common_fxc.h, common_vs_fxc.h and common_ps_fxc.h (the Source SDK's
// shader sources); each says which function it follows. The licence of those sources applies
// to the ported functions.
//========= Copyright Valve Corporation, All rights reserved. ============//
#ifndef G64_COMMON_HLSLI
#define G64_COMMON_HLSLI

#include "../abi/g64_abi.h"

#define G64_ROOT_SIGNATURE \
    "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), " \
    "CBV(b0), CBV(b1), CBV(b2), CBV(b3), CBV(b4), " \
    "DescriptorTable(SRV(t0, numDescriptors = 16)), " \
    "DescriptorTable(Sampler(s0, numDescriptors = 16)), " \
    "CBV(b5)"

ConstantBuffer<FrameConstants> g_frame : register(b0);
ConstantBuffer<ObjectConstants> g_object : register(b1);

// common_fxc.h GammaToLinear: the engine's 2.2 power curve, used on vertex colours and static light.
float3 GammaToLinear(float3 gamma) { return pow(gamma, 2.2f); }

// The stock shaders compile pow to exp(y * log(x)), where Direct3D 9 defines 0 * infinity as 0: a zero
// exponent gives 1 even for a zero base (DXIL's pow gives NaN there).
float PowDirect3D9(float x, float y) { return y == 0.0f ? 1.0f : pow(x, y); }

// The exact sRGB decode: the value that an sRGB render target converts back to `encoded`.
float3 SrgbToLinear(float3 encoded)
{
    return select(encoded <= 0.04045f, encoded / 12.92f, pow((encoded + 0.055f) / 1.055f, 2.4f));
}

// common_fxc.h bumpBasis: the three directions the lightmaps of a bumped surface were lit from, in tangent space.
static const float OO_SQRT_3 = 0.57735025882720947f;
static const float3 bumpBasis[3] = {
    float3(0.81649661064147949f, 0.0f, OO_SQRT_3),
    float3(-0.40824833512306213f, 0.70710676908493042f, OO_SQRT_3),
    float3(-0.40824821591377258f, -0.7071068286895752f, OO_SQRT_3)
};

// common_fxc.h CalcReflectionVectorUnnormalized: r = 2 (n.v) n - (n.n) v, scaled by n.n so the
// cubemap lookup does not need the normalisation.
float3 CalcReflectionVectorUnnormalized(float3 normal, float3 eyeVector)
{
    float nDotV = dot(normal, eyeVector);
    return 2.0f * normal * nDotV - eyeVector * dot(normal, normal);
}

#define G64_PIXEL_FOG_RANGE 0
#define G64_PIXEL_FOG_HEIGHT 1

// common_ps_fxc.h CalcWaterFogAlpha
float WaterFogFactor(float waterZ, float eyeZ, float worldZ, float projZ, float fogOORange)
{
    float depthFromWater = waterZ - worldZ;
    float depthFromEye = eyeZ - worldZ;
    float f = saturate(depthFromWater * (1.0f / depthFromEye));
    return saturate(f * projZ * fogOORange);
}

// common_ps_fxc.h CalcRangeFog
float RangeFogFactor(float projZ, float fogStartOverRange, float fogMaxDensity, float fogOORange)
{
    return saturate(min(fogMaxDensity, (projZ * fogOORange) - fogStartOverRange));
}

// common_ps_fxc.h CalcPixelFogFactor, with the fog type chosen per draw instead of per combo.
float PixelFogFactor(uint fogType, float eyeZ, float worldZ, float projZ)
{
    float4 p = g_frame.fogParams;
    if (fogType == G64_FOG_HEIGHT)
        return WaterFogFactor(p.y, eyeZ, worldZ, projZ, p.w);
    return RangeFogFactor(projZ, p.x, p.z, p.w);
}

// The colour fog blends toward: the frame's fog colour, black for the additive passes (the stock
// shaders' FogToBlack) or grey for the modulating ones (FogToGrey), which the renderer says in drawState.w.
float3 PassFogColor()
{
    if (g_object.drawState.w == 2)
        return float3(0.5f, 0.5f, 0.5f);
    return g_object.drawState.w != 0 ? float3(0, 0, 0) : g_frame.fogColor.rgb;
}

// common_ps_fxc.h BlendPixelFog
float3 BlendPixelFog(float3 color, float fogFactor, uint fogType)
{
    if (fogType == G64_FOG_HEIGHT)
        return lerp(color, PassFogColor(), saturate(fogFactor));
    fogFactor = saturate(fogFactor);
    return lerp(color, PassFogColor(), fogFactor * fogFactor);
}

// vertexlit_and_unlit_generic_ps2x.fxc CalcPixelFogFactorConst and BlendPixelFogConst: the same
// fog with the type as a number, which that shader uses for both fog types.
float PixelFogFactorConst(float fogType, float eyeZ, float worldZ, float projZ)
{
    float4 p = g_frame.fogParams;
    float depthBelowWater = fogType * p.y - worldZ;
    float depthBelowEye = fogType * eyeZ - worldZ;
    float frac = (depthBelowEye == 0) ? 1 : saturate(depthBelowWater / depthBelowEye);
    return saturate(min(p.z, projZ * p.w * frac - p.x));
}

float3 BlendPixelFogConst(float3 color, float fogFactor, float fogType)
{
    fogFactor = lerp(fogFactor * fogFactor, fogFactor, fogType);
    return lerp(color, PassFogColor(), fogFactor);
}

// common_ps_fxc.h DepthToDestAlpha: the depth the soft particles read back from the alpha channel.
float DepthToDestAlpha(float projZ) { return projZ * g_frame.fogColor.w; }

// Texture combine modes of $detailblendmode (common_ps_fxc.h TCOMBINE_*).
#define TCOMBINE_RGB_EQUALS_BASE_x_DETAILx2 0
#define TCOMBINE_RGB_ADDITIVE 1
#define TCOMBINE_DETAIL_OVER_BASE 2
#define TCOMBINE_FADE 3
#define TCOMBINE_BASE_OVER_DETAIL 4
#define TCOMBINE_RGB_ADDITIVE_SELFILLUM 5
#define TCOMBINE_RGB_ADDITIVE_SELFILLUM_THRESHOLD_FADE 6
#define TCOMBINE_MOD2X_SELECT_TWO_PATTERNS 7
#define TCOMBINE_MULTIPLY 8
#define TCOMBINE_MASK_BASE_BY_DETAIL_ALPHA 9
#define TCOMBINE_SSBUMP_BUMP 10
#define TCOMBINE_SSBUMP_NOBUMP 11

// common_ps_fxc.h TextureCombine. combineMode is a compile-time constant, so only the branch
// of the mode in use is compiled.
float4 TextureCombine(float4 baseColor, float4 detailColor, int combineMode, float blendFactor)
{
    if (combineMode == TCOMBINE_MOD2X_SELECT_TWO_PATTERNS)
    {
        float3 dc = lerp(detailColor.r, detailColor.a, baseColor.a);
        baseColor.rgb *= lerp(float3(1, 1, 1), 2.0f * dc, blendFactor);
    }
    if (combineMode == TCOMBINE_RGB_EQUALS_BASE_x_DETAILx2)
        baseColor.rgb *= lerp(float3(1, 1, 1), 2.0f * detailColor.rgb, blendFactor);
    if (combineMode == TCOMBINE_RGB_ADDITIVE)
        baseColor.rgb += blendFactor * detailColor.rgb;
    if (combineMode == TCOMBINE_DETAIL_OVER_BASE)
    {
        float blend = blendFactor * detailColor.a;
        baseColor.rgb = lerp(baseColor.rgb, detailColor.rgb, blend);
    }
    if (combineMode == TCOMBINE_FADE)
        baseColor = lerp(baseColor, detailColor, blendFactor);
    if (combineMode == TCOMBINE_BASE_OVER_DETAIL)
    {
        float blend = blendFactor * (1 - baseColor.a);
        baseColor.rgb = lerp(baseColor.rgb, detailColor.rgb, blend);
        baseColor.a = detailColor.a;
    }
    if (combineMode == TCOMBINE_MULTIPLY)
        baseColor = lerp(baseColor, baseColor * detailColor, blendFactor);
    if (combineMode == TCOMBINE_MASK_BASE_BY_DETAIL_ALPHA)
        baseColor.a = lerp(baseColor.a, baseColor.a * detailColor.a, blendFactor);
    if (combineMode == TCOMBINE_SSBUMP_NOBUMP)
        baseColor.rgb = baseColor.rgb * dot(detailColor.rgb, 2.0f / 3.0f);
    return baseColor;
}

// common_ps_fxc.h TextureCombinePostLighting: the modes that add the detail after lighting.
float3 TextureCombinePostLighting(float3 litBaseColor, float4 detailColor, int combineMode, float blendFactor)
{
    if (combineMode == TCOMBINE_RGB_ADDITIVE_SELFILLUM)
        litBaseColor += blendFactor * detailColor.rgb;
    if (combineMode == TCOMBINE_RGB_ADDITIVE_SELFILLUM_THRESHOLD_FADE)
    {
        float f = blendFactor - 0.5f;
        float mult = (f >= 0) ? 1.0f / blendFactor : 4 * blendFactor;
        float add = (f >= 0) ? 1.0f - mult : -0.5f * mult;
        litBaseColor += saturate(mult * detailColor.rgb + add);
    }
    return litBaseColor;
}

// The 2x3 texture transform of a material: dot(uv, row.xy) + row.w, as the stock vertex shaders do.
float2 TransformTexCoord(float2 uv, float4 rows[2])
{
    return float2(dot(uv, rows[0].xy) + rows[0].w, dot(uv, rows[1].xy) + rows[1].w);
}

#endif
