// Tests of pass_state.h: the fixed-function state of a g64shaders pass as snapshot fields, and the colour view the draw binds for
// it. No device. Included by sa12test.cpp after reversedztest.inc.

#include "pass_state.h"

namespace passstate
{
sa12::Snapshot Defaults()
{
    sa12::Snapshot s{};
    s.zFunc = SHADER_DEPTHFUNC_NEAREROREQUAL;
    s.zWrite = s.zTest = s.colorWrite = 1;
    s.src = SHADER_BLEND_ONE;
    s.dst = SHADER_BLEND_ZERO;
    s.cull = 1;
    s.srgbWrite = 1;
    s.fog = SHADER_FOGMODE_FOGCOLOR;
    return s;
}

sa12::Snapshot Of(const g64::PassState& pass)
{
    sa12::Snapshot s = Defaults();
    sa12::ApplyPassState(pass, s);
    return s;
}

void PassStateTests()
{
    printf("g64shaders pass state\n");
    g64::PassState plain;
    const sa12::Snapshot opaque = Of(plain);
    Check(opaque.srgbWrite == 1 && !opaque.blend && opaque.zTest && opaque.zWrite && opaque.cull && opaque.fog == SHADER_FOGMODE_FOGCOLOR &&
              opaque.zFunc == SHADER_DEPTHFUNC_NEAREROREQUAL && opaque.polyOffset == SHADER_POLYOFFSET_DISABLE,
          "a default pass is an opaque, sRGB-writing, fogged, depth tested and depth writing snapshot");

    // DecalModulate: the pass shader_decal_modulate.cpp builds.
    g64::PassState decal;
    decal.blend = g64::BlendMode::Modulate2x;
    decal.cullBackFaces = false;
    decal.depthWrite = false;
    decal.decalDepthBias = true;
    decal.gammaTarget = true;
    decal.fog = g64::FogMode::Grey;
    const sa12::Snapshot s = Of(decal);
    Check(s.srgbWrite == 0, "a gamma target pass writes the target's linear view (srgbWrite 0)");
    Check(s.blend && s.src == SHADER_BLEND_DST_COLOR && s.dst == SHADER_BLEND_SRC_COLOR && s.blendSeparate &&
              s.srcA == SHADER_BLEND_DST_ALPHA && s.dstA == SHADER_BLEND_SRC_ALPHA,
          "Modulate2x: destination times source colour, destination and source alpha for the alpha channel");
    Check(!s.cull && s.zTest && !s.zWrite && s.polyOffset == SHADER_POLYOFFSET_DECAL && s.fog == SHADER_FOGMODE_GREY && !s.alphaWrite,
          "the decal passes no culling, tests depth without writing it, takes the decal offset and fogs toward grey");

    g64::PassState sprite = plain;
    sprite.blend = g64::BlendMode::Alpha;
    sprite.depthEqual = true;
    sprite.alphaWrite = true;
    const sa12::Snapshot a = Of(sprite);
    Check(a.srgbWrite == 1 && a.blend && !a.blendSeparate && a.zFunc == SHADER_DEPTHFUNC_EQUAL && a.alphaWrite,
          "a pass that is not a gamma target keeps the sRGB view; an equal depth test and alpha writes carry over");

    struct Factors { g64::BlendMode mode; uint8_t src, dst; };
    const Factors modes[] = {
        { g64::BlendMode::AlphaAdd, SHADER_BLEND_SRC_ALPHA, SHADER_BLEND_ONE },
        { g64::BlendMode::Add, SHADER_BLEND_ONE, SHADER_BLEND_ONE },
        { g64::BlendMode::InvAlphaAdd, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, SHADER_BLEND_ONE },
        { g64::BlendMode::PremultipliedAlpha, SHADER_BLEND_ONE, SHADER_BLEND_ONE_MINUS_SRC_ALPHA },
        { g64::BlendMode::InverseAlpha, SHADER_BLEND_ONE_MINUS_SRC_ALPHA, SHADER_BLEND_SRC_ALPHA },
    };
    bool factorsMatch = true;
    for (const Factors& m : modes)
    {
        g64::PassState pass = plain;
        pass.blend = m.mode;
        const sa12::Snapshot b = Of(pass);
        factorsMatch &= b.blend && b.src == m.src && b.dst == m.dst && !b.blendSeparate;
    }
    Check(factorsMatch, "every other blend mode maps to its factors, with the alpha channel left to the colour factors");
}
}   // namespace passstate
