// The fixed-function state of one pass of a prepared draw (docs/g64shaders.md 2.4). A header of its own so that the renderer's
// sa12 code, which is not built as C++20, can read it without the rest of g64shaders.h.
#pragma once
#include <cstdint>

namespace g64
{
enum class BlendMode : uint8_t
{
    None,
    Alpha,            // src alpha, 1 - src alpha
    AlphaAdd,         // src alpha, one
    Add,              // one, one
    InvAlphaAdd,      // 1 - src alpha, one (second pass of kRenderTransAlphaAdd)
    PremultipliedAlpha,   // one, 1 - src alpha
    InverseAlpha,         // 1 - src alpha, src alpha (the masked refraction)
    Modulate2x,           // destination colour, source colour: twice the product, so that 0.5 leaves the target as it is (decals)
};

// Grey fades toward 0.5, the colour that leaves a Modulate2x target unchanged.
enum class FogMode : uint8_t { FogColor, Black, Grey };

struct PassState
{
    BlendMode blend = BlendMode::None;
    bool cullBackFaces = true;
    bool depthTest = true;
    bool depthWrite = true;
    bool depthEqual = false;       // the depth test passes only at equal depth (an alpha-tested flashlight pass)
    bool alphaWrite = false;
    bool decalDepthBias = false;   // the stock decal polygon offset: the surface draws in front of the one it lies on
    bool gammaTarget = false;      // the pass writes and blends gamma values: bind the target's non-sRGB view (the stock
                                   // pass turns sRGB writes off, as sa12 does for D3DRS_SRGBWRITEENABLE 0)
    FogMode fog = FogMode::FogColor;
};
}   // namespace g64
