// The shader API's snapshot record (shadow.h fills it; the draw reads it).
#pragma once
#include <cstdint>

namespace sa12
{
// One snapshot: plain bytes (compared and hashed as such), so every field is set explicitly.
struct Snapshot
{
    // depth
    uint8_t zFunc, zTest, zWrite, polyOffset;
    // writes and blending
    uint8_t colorWrite, alphaWrite, blend, blendSeparate;
    uint8_t src, dst, op, srcA;
    uint8_t dstA, opA, alphaTest, alphaFunc;
    uint8_t alphaRef, fill, cull, alphaToCoverage;
    // stencil
    uint8_t stencil, stencilFunc, stencilPass, stencilFail;
    uint8_t stencilZFail, stencilRef, pad0, pad1;
    uint32_t stencilMask, stencilWriteMask;
    // output and samplers (one bit per sampler)
    uint8_t srgbWrite, fog, fogGammaOff, pad2;
    uint16_t texEnabled, srgbRead, shadowFilter, pad3;
    // shaders: interned file names and static combo indices
    int32_t vs, ps, vsStatic, psStatic;
    uint64_t vertexUsage;
    uint32_t morphUsage, drawFlags;
    // fixed-function state, kept for materials that ask for it
    uint8_t lighting, specular, vertexBlend, constColor;
    uint8_t constAlpha, vertexAlpha, alphaPipe, customPipe;
    uint8_t customStages, diffuseSource, texGenMask, pad4;
    uint8_t texOps[8][2][3];   // per stage: color and alpha op, arg1, arg2
    float overbright[8];
    // the shadow map's depth bias (IShaderAPI::SetShadowDepthBiasFactors), set when a draw uses SHADER_POLYOFFSET_SHADOW_BIAS
    float shadowSlopeBias, shadowDepthBias;
    // fixed function as D3D9 ran it (computed at TakeSnapshot, ff.h): per stage the D3DTOP and
    // D3DTA values of colour op, arg1, arg2, alpha op, arg1, arg2, and the texture coordinate
    uint8_t texAlphaMask, ffUsed, ffModulate, pad5;
    uint8_t ff[8][6];
    uint8_t ffTexCoord[8];

    bool UsesShaders() const { return vs >= 0; }
};
static_assert(sizeof(Snapshot) % 4 == 0, "snapshot packing");
}   // namespace sa12
