// The fixed-function state of a g64shaders pass (PassState, docs/g64shaders.md 2.4) as sa12 snapshot fields, for the draw that
// takes PreparedPass instead of a stock shader's snapshot. Only what PassState says is written: shaders, vertex format and the
// rest of the snapshot are the caller's.
//
// Direct3D 9 selected the sRGB view of the colour target with D3DRS_SRGBWRITEENABLE, which sa12 keeps as Snapshot::srgbWrite, and
// Renderer::Draw binds the target's linear view when it is 0. A pass with `gammaTarget` (DecalModulate) writes and blends gamma
// values, so it is a snapshot with srgbWrite 0, and the view choice there needs no other change.
#pragma once
#include <cstdint>

#include "snapshot.h"
#include "../shaders/pass_state.h"

namespace sa12
{
// The blend factors of a BlendMode, colour and alpha. Direct3D 12 has no colour factors for the alpha channel, so Modulate2x
// takes the destination and source alpha there (docs/g64shaders.md 2.4, item 3).
struct PassBlend
{
    bool enabled;
    uint8_t src, dst;
    bool separateAlpha;
    uint8_t srcAlpha, dstAlpha;
};

inline PassBlend BlendOfPass(g64::BlendMode mode)
{
    switch (mode)
    {
    case g64::BlendMode::Alpha: return { true, SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, false, 0, 0 };
    case g64::BlendMode::AlphaAdd: return { true, SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE, false, 0, 0 };
    case g64::BlendMode::Add: return { true, SHADER_BLEND_ONE, SHADER_BLEND_ONE, false, 0, 0 };
    case g64::BlendMode::InvAlphaAdd: return { true, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, SHADER_BLEND_ONE, false, 0, 0 };
    case g64::BlendMode::PremultipliedAlpha: return { true, SHADER_BLEND_ONE, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, false, 0, 0 };
    case g64::BlendMode::InverseAlpha: return { true, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, SHADER_BLEND_SRC_ALPHA, false, 0, 0 };
    case g64::BlendMode::Modulate2x:
        return { true, SHADER_BLEND_DST_COLOR, SHADER_BLEND_SRC_COLOR, true, SHADER_BLEND_DST_ALPHA, SHADER_BLEND_SRC_ALPHA };
    case g64::BlendMode::None: break;
    }
    return { false, SHADER_BLEND_ONE, SHADER_BLEND_ZERO, false, 0, 0 };
}

inline uint8_t FogOfPass(g64::FogMode mode)
{
    switch (mode)
    {
    case g64::FogMode::Black: return SHADER_FOGMODE_BLACK;
    case g64::FogMode::Grey: return SHADER_FOGMODE_GREY;
    case g64::FogMode::FogColor: break;
    }
    return SHADER_FOGMODE_FOGCOLOR;
}

// Writes the pass's fixed-function state into `s`, which has the shadow state's defaults (Shadow::SetDefaultState).
inline void ApplyPassState(const g64::PassState& pass, Snapshot& s)
{
    const PassBlend blend = BlendOfPass(pass.blend);
    s.blend = blend.enabled;
    s.src = blend.src;
    s.dst = blend.dst;
    s.blendSeparate = blend.separateAlpha;
    if (blend.separateAlpha)
    {
        s.srcA = blend.srcAlpha;
        s.dstA = blend.dstAlpha;
    }
    s.cull = pass.cullBackFaces;
    s.zTest = pass.depthTest;
    s.zWrite = pass.depthWrite;
    s.zFunc = pass.depthEqual ? SHADER_DEPTHFUNC_EQUAL : SHADER_DEPTHFUNC_NEAREROREQUAL;
    s.alphaWrite = pass.alphaWrite;
    s.polyOffset = pass.decalDepthBias ? SHADER_POLYOFFSET_DECAL : SHADER_POLYOFFSET_DISABLE;
    s.srgbWrite = !pass.gammaTarget;
    s.fog = FogOfPass(pass.fog);
}
}   // namespace sa12
