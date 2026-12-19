// The two depth conventions of the D3D12 shader API.
//
// Stock (the reference's): 24-bit fixed point depth (16-bit for the small shadow maps), 0 at the near
// plane and 1 at the far plane, cleared to 1, a nearer surface passes LESS or LESS_EQUAL. Source's near
// plane is 7 units and its far plane 30000, so a fixed point step is a fraction of a unit at a few
// hundred units and several units at a few thousand: decals, overlays and distant surfaces fight.
//
// Reversed (gfx_reversed_z): 32-bit float depth, 1 at the near plane and 0 at the far plane, cleared
// to 0, a nearer surface passes GREATER or GREATER_EQUAL. A float's steps shrink with its value, and
// the value of a surface falls with its distance, so the steps shrink where the stock mapping's grow.
// Only the renderer knows: the game and Lua see the matrices they set, a depth clear of 1, and the
// stock compare functions. Which convention a draw is in follows its depth buffer's format (a float
// format is reversed), so every place that decides something from the depth format already follows.
//
// Included by frame.h, texture.h and draw.h.
#pragma once
#include <d3d12.h>

namespace sa12
{
inline bool IsReversedDepth(DXGI_FORMAT dsv) { return dsv == DXGI_FORMAT_D32_FLOAT || dsv == DXGI_FORMAT_D32_FLOAT_S8X24_UINT; }

// The depth-stencil format a reversed buffer uses in place of a stock one: 24 bits with stencil become
// a float with stencil, 16 bits (shadow maps, no stencil) a plain float.
inline DXGI_FORMAT ReversedDepthFormat(DXGI_FORMAT stock)
{
    switch (stock)
    {
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default: return stock;
    }
}

// What the format's depth plane reads as in a shader (the stock one is R24_UNORM_X8_TYPELESS).
inline DXGI_FORMAT DepthReadFormat(DXGI_FORMAT dsv)
{
    switch (dsv)
    {
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The depth stored for the far plane in each convention: what a clear to "everything is far" writes.
constexpr float StockFarDepth = 1.0f, ReversedFarDepth = 0.0f;

// A depth the game asks for (a clear value) in the buffer's convention.
inline float ToBufferDepth(float stockDepth, bool reversed) { return reversed ? 1.0f - stockDepth : stockDepth; }

// A stock depth compare function as the same test reads in a reversed buffer: the order of the values is
// the opposite, so "less" becomes "greater" and the equality tests stay.
inline D3D12_COMPARISON_FUNC ReversedCompare(D3D12_COMPARISON_FUNC f)
{
    switch (f)
    {
    case D3D12_COMPARISON_FUNC_LESS: return D3D12_COMPARISON_FUNC_GREATER;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    case D3D12_COMPARISON_FUNC_GREATER: return D3D12_COMPARISON_FUNC_LESS;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    default: return f;
    }
}

// The compare of a shadow map sample: the receiver's depth against the map's, lit when it is not behind it.
inline D3D12_COMPARISON_FUNC ShadowCompare(bool reversed) { return reversed ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL; }

// The viewport of a draw in a reversed buffer. The projection the shaders get is reversed (dynamic.h), so a
// depth the stock viewport would give as min + z * (max - min) is wanted as 1 minus that, and in terms of the
// reversed z' = 1 - z it is (1 - max) + z' * (max - min): the range's ends become 1 - max and 1 - min.
inline D3D12_VIEWPORT ReversedViewport(D3D12_VIEWPORT stock)
{
    D3D12_VIEWPORT v = stock;
    v.MinDepth = 1.0f - stock.MaxDepth; v.MaxDepth = 1.0f - stock.MinDepth;
    return v;
}
// The viewport of the quad that clears the depth buffer where the stencil allows (ClearBuffersObeyStencil).
// Its vertices are in clip space at the far plane (z 1) and the shader may or may not take them through the
// matrices; a range of the far value alone writes the far value of the reversed buffer either way.
inline D3D12_VIEWPORT FarDepthViewport(D3D12_VIEWPORT stock)
{
    D3D12_VIEWPORT v = stock;
    v.MinDepth = v.MaxDepth = ReversedFarDepth;
    return v;
}
}  // namespace sa12
