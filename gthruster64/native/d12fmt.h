// Direct3D 9 formats on Direct3D 12 (stage 3 of the D3D12 backend, docs/d3d12-backend.md).
//
// The formats are the ones shaderapidx9 can ask for (sdk2013 colorformatdx8 and imageformat),
// plus the vendor FOURCCs it probes. Each D3D9 format maps to:
//   - the resource format (typeless where an sRGB view may be needed, depth formats always);
//   - the shader view, linear and sRGB, with a component mapping that gives D3D9's answers for
//     missing channels (L8 reads (l, l, l, 1), R32F reads (r, 1, 1, 1), X8R8G8B8 alpha reads 1);
//   - the render target / depth view;
//   - how locked data is converted when D3D12 has no format with the same bytes.
#pragma once
#include <d3d9.h>
#include <d3d12.h>
#include <cstdint>
#include <cstring>

namespace d12
{
enum Convert : uint8_t
{
    Cv_None,         // same bytes
    Cv_RGB24,        // R8G8B8 (3 bytes) -> B8G8R8A8, alpha 1
    Cv_RGB16,        // R5G6B5 / X1R5G5B5 / A1R5G5B5 / A4R4G4B4 -> B8G8R8A8
    Cv_XLVU,         // X8L8V8U8 -> R8G8B8A8_SNORM-like: (u, v) signed, l unsigned
};

struct Format
{
    D3DFORMAT d9;
    DXGI_FORMAT res, srv, srvSrgb, rtv, rtvSrgb, dsv;
    uint8_t bytes;      // bytes per pixel, or per 4x4 block when block is set
    bool block;
    bool depth;
    bool stencil;
    Convert cv;
    uint8_t lockBytes;  // bytes per pixel as the application locks it (differs when converted)
    UINT mapping;       // D3D12 shader 4-component mapping
};

constexpr D3DFORMAT FourCC(char a, char b, char c, char d) { return D3DFORMAT(uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24); }
constexpr D3DFORMAT Fmt_INTZ = FourCC('I', 'N', 'T', 'Z'), Fmt_RAWZ = FourCC('R', 'A', 'W', 'Z'), Fmt_NULL = FourCC('N', 'U', 'L', 'L'),
                    Fmt_DF16 = FourCC('D', 'F', '1', '6'), Fmt_DF24 = FourCC('D', 'F', '2', '4'),
                    Fmt_ATI1 = FourCC('A', 'T', 'I', '1'), Fmt_ATI2 = FourCC('A', 'T', 'I', '2');

constexpr UINT Map(int r, int g, int b, int a) { return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(r, g, b, a); }
constexpr int C0 = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, C1 = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
constexpr UINT MapRGBA = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

#define D12_F(d9, res, srv, srgb, rtv, rtvs, dsv, bytes, block, depth, stencil, cv, lockBytes, map) \
    Format{ d9, DXGI_FORMAT_##res, DXGI_FORMAT_##srv, DXGI_FORMAT_##srgb, DXGI_FORMAT_##rtv, DXGI_FORMAT_##rtvs, DXGI_FORMAT_##dsv, bytes, block, depth, stencil, cv, lockBytes, map }

inline const Format g_formats[] = {
    // colour
    D12_F(D3DFMT_A8R8G8B8, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_None, 4, MapRGBA),
    D12_F(D3DFMT_X8R8G8B8, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_None, 4, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_A8B8G8R8, R8G8B8A8_TYPELESS, R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB, R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_None, 4, MapRGBA),
    D12_F(D3DFMT_X8B8G8R8, R8G8B8A8_TYPELESS, R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB, R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_None, 4, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_R8G8B8, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_RGB24, 3, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_R5G6B5, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_RGB16, 2, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_X1R5G5B5, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_RGB16, 2, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_A1R5G5B5, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_RGB16, 2, MapRGBA),
    D12_F(D3DFMT_A4R4G4B4, B8G8R8A8_TYPELESS, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, B8G8R8A8_UNORM, B8G8R8A8_UNORM_SRGB, UNKNOWN, 4, false, false, false, Cv_RGB16, 2, MapRGBA),
    D12_F(D3DFMT_A2B10G10R10, R10G10B10A2_UNORM, R10G10B10A2_UNORM, R10G10B10A2_UNORM, R10G10B10A2_UNORM, R10G10B10A2_UNORM, UNKNOWN, 4, false, false, false, Cv_None, 4, MapRGBA),
    D12_F(D3DFMT_L8, R8_UNORM, R8_UNORM, R8_UNORM, R8_UNORM, R8_UNORM, UNKNOWN, 1, false, false, false, Cv_None, 1, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_A8L8, R8G8_UNORM, R8G8_UNORM, R8G8_UNORM, R8G8_UNORM, R8G8_UNORM, UNKNOWN, 2, false, false, false, Cv_None, 2, Map(0, 0, 0, 1)),
    D12_F(D3DFMT_A8, A8_UNORM, A8_UNORM, A8_UNORM, A8_UNORM, A8_UNORM, UNKNOWN, 1, false, false, false, Cv_None, 1, Map(C0, C0, C0, 3)),
    D12_F(D3DFMT_L16, R16_UNORM, R16_UNORM, R16_UNORM, R16_UNORM, R16_UNORM, UNKNOWN, 2, false, false, false, Cv_None, 2, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_V8U8, R8G8_SNORM, R8G8_SNORM, R8G8_SNORM, R8G8_SNORM, R8G8_SNORM, UNKNOWN, 2, false, false, false, Cv_None, 2, Map(0, 1, C1, C1)),
    D12_F(D3DFMT_Q8W8V8U8, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, UNKNOWN, 4, false, false, false, Cv_None, 4, MapRGBA),
    D12_F(D3DFMT_X8L8V8U8, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, R8G8B8A8_SNORM, UNKNOWN, 4, false, false, false, Cv_XLVU, 4, Map(0, 1, 2, C1)),
    D12_F(D3DFMT_G16R16, R16G16_UNORM, R16G16_UNORM, R16G16_UNORM, R16G16_UNORM, R16G16_UNORM, UNKNOWN, 4, false, false, false, Cv_None, 4, Map(0, 1, C1, C1)),
    D12_F(D3DFMT_A16B16G16R16, R16G16B16A16_UNORM, R16G16B16A16_UNORM, R16G16B16A16_UNORM, R16G16B16A16_UNORM, R16G16B16A16_UNORM, UNKNOWN, 8, false, false, false, Cv_None, 8, MapRGBA),
    D12_F(D3DFMT_R16F, R16_FLOAT, R16_FLOAT, R16_FLOAT, R16_FLOAT, R16_FLOAT, UNKNOWN, 2, false, false, false, Cv_None, 2, Map(0, C1, C1, C1)),
    D12_F(D3DFMT_G16R16F, R16G16_FLOAT, R16G16_FLOAT, R16G16_FLOAT, R16G16_FLOAT, R16G16_FLOAT, UNKNOWN, 4, false, false, false, Cv_None, 4, Map(0, 1, C1, C1)),
    D12_F(D3DFMT_A16B16G16R16F, R16G16B16A16_FLOAT, R16G16B16A16_FLOAT, R16G16B16A16_FLOAT, R16G16B16A16_FLOAT, R16G16B16A16_FLOAT, UNKNOWN, 8, false, false, false, Cv_None, 8, MapRGBA),
    D12_F(D3DFMT_R32F, R32_FLOAT, R32_FLOAT, R32_FLOAT, R32_FLOAT, R32_FLOAT, UNKNOWN, 4, false, false, false, Cv_None, 4, Map(0, C1, C1, C1)),
    D12_F(D3DFMT_G32R32F, R32G32_FLOAT, R32G32_FLOAT, R32G32_FLOAT, R32G32_FLOAT, R32G32_FLOAT, UNKNOWN, 8, false, false, false, Cv_None, 8, Map(0, 1, C1, C1)),
    D12_F(D3DFMT_A32B32G32R32F, R32G32B32A32_FLOAT, R32G32B32A32_FLOAT, R32G32B32A32_FLOAT, R32G32B32A32_FLOAT, R32G32B32A32_FLOAT, UNKNOWN, 16, false, false, false, Cv_None, 16, MapRGBA),
    // block compressed
    D12_F(D3DFMT_DXT1, BC1_TYPELESS, BC1_UNORM, BC1_UNORM_SRGB, UNKNOWN, UNKNOWN, UNKNOWN, 8, true, false, false, Cv_None, 8, MapRGBA),
    D12_F(D3DFMT_DXT2, BC2_TYPELESS, BC2_UNORM, BC2_UNORM_SRGB, UNKNOWN, UNKNOWN, UNKNOWN, 16, true, false, false, Cv_None, 16, MapRGBA),
    D12_F(D3DFMT_DXT3, BC2_TYPELESS, BC2_UNORM, BC2_UNORM_SRGB, UNKNOWN, UNKNOWN, UNKNOWN, 16, true, false, false, Cv_None, 16, MapRGBA),
    D12_F(D3DFMT_DXT4, BC3_TYPELESS, BC3_UNORM, BC3_UNORM_SRGB, UNKNOWN, UNKNOWN, UNKNOWN, 16, true, false, false, Cv_None, 16, MapRGBA),
    D12_F(D3DFMT_DXT5, BC3_TYPELESS, BC3_UNORM, BC3_UNORM_SRGB, UNKNOWN, UNKNOWN, UNKNOWN, 16, true, false, false, Cv_None, 16, MapRGBA),
    // ATI1N reads (r, 0, 0, 1): BC4's own mapping, which sa12's texture.h uses too
    D12_F(Fmt_ATI1, BC4_UNORM, BC4_UNORM, BC4_UNORM, UNKNOWN, UNKNOWN, UNKNOWN, 8, true, false, false, Cv_None, 8, MapRGBA),
    // ATI2 keeps Y in its first block and X in its second; Direct3D 9 reads it as (second, first, 1, 1)
    D12_F(Fmt_ATI2, BC5_UNORM, BC5_UNORM, BC5_UNORM, UNKNOWN, UNKNOWN, UNKNOWN, 16, true, false, false, Cv_None, 16, Map(1, 0, C1, C1)),
    // depth (the shader view of a depth texture gives depth in red; INTZ in every channel)
    D12_F(D3DFMT_D16, R16_TYPELESS, R16_UNORM, R16_UNORM, UNKNOWN, UNKNOWN, D16_UNORM, 2, false, true, false, Cv_None, 2, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D16_LOCKABLE, R16_TYPELESS, R16_UNORM, R16_UNORM, UNKNOWN, UNKNOWN, D16_UNORM, 2, false, true, false, Cv_None, 2, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D15S1, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D24S8, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D24X8, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, false, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D24X4S4, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D24FS8, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D32, R32_TYPELESS, R32_FLOAT, R32_FLOAT, UNKNOWN, UNKNOWN, D32_FLOAT, 4, false, true, false, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(D3DFMT_D32F_LOCKABLE, R32_TYPELESS, R32_FLOAT, R32_FLOAT, UNKNOWN, UNKNOWN, D32_FLOAT, 4, false, true, false, Cv_None, 4, Map(0, 0, 0, C1)),
    D12_F(Fmt_INTZ, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, 0)),
    D12_F(Fmt_RAWZ, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, true, Cv_None, 4, Map(0, 0, 0, 0)),
    D12_F(Fmt_DF24, R24G8_TYPELESS, R24_UNORM_X8_TYPELESS, R24_UNORM_X8_TYPELESS, UNKNOWN, UNKNOWN, D24_UNORM_S8_UINT, 4, false, true, false, Cv_None, 4, Map(0, 0, 0, 0)),
    D12_F(Fmt_DF16, R16_TYPELESS, R16_UNORM, R16_UNORM, UNKNOWN, UNKNOWN, D16_UNORM, 2, false, true, false, Cv_None, 2, Map(0, 0, 0, 0)),
    // a render target with no memory: colour writes are dropped
    D12_F(Fmt_NULL, UNKNOWN, UNKNOWN, UNKNOWN, UNKNOWN, UNKNOWN, UNKNOWN, 0, false, false, false, Cv_None, 0, MapRGBA),
};
#undef D12_F

inline const Format* Find(D3DFORMAT f)
{
    for (auto& x : g_formats) if (x.d9 == f) return &x;
    return nullptr;
}

// Pitch and row count of a level as the application sees it when locking.
inline void LockLayout(const Format& f, UINT w, UINT h, UINT& pitch, UINT& rows)
{
    if (f.block) { pitch = ((w + 3) / 4) * f.lockBytes; rows = (h + 3) / 4; }
    else { pitch = w * f.lockBytes; rows = h; }
}

// Converts one row of locked data to the resource format. w counts pixels, or blocks for
// block-compressed formats.
inline void ConvertRow(const Format& f, const uint8_t* src, uint8_t* dst, UINT w)
{
    switch (f.cv)
    {
    case Cv_None: memcpy(dst, src, size_t(w) * f.bytes); break;
    case Cv_RGB24:
        for (UINT x = 0; x < w; x++) { dst[x * 4] = src[x * 3]; dst[x * 4 + 1] = src[x * 3 + 1]; dst[x * 4 + 2] = src[x * 3 + 2]; dst[x * 4 + 3] = 255; }
        break;
    case Cv_RGB16:
        for (UINT x = 0; x < w; x++)
        {
            uint32_t p = uint32_t(src[x * 2]) | uint32_t(src[x * 2 + 1]) << 8, r, g, b, a = 255;
            if (f.d9 == D3DFMT_R5G6B5) { r = p >> 11 & 31; g = p >> 5 & 63; b = p & 31; r = r * 255 / 31; g = g * 255 / 63; b = b * 255 / 31; }
            else if (f.d9 == D3DFMT_A4R4G4B4) { a = (p >> 12 & 15) * 17; r = (p >> 8 & 15) * 17; g = (p >> 4 & 15) * 17; b = (p & 15) * 17; }
            else { r = (p >> 10 & 31) * 255 / 31; g = (p >> 5 & 31) * 255 / 31; b = (p & 31) * 255 / 31; if (f.d9 == D3DFMT_A1R5G5B5) a = (p >> 15) ? 255 : 0; }
            dst[x * 4] = uint8_t(b); dst[x * 4 + 1] = uint8_t(g); dst[x * 4 + 2] = uint8_t(r); dst[x * 4 + 3] = uint8_t(a);
        }
        break;
    case Cv_XLVU:
        for (UINT x = 0; x < w; x++) { dst[x * 4] = src[x * 4]; dst[x * 4 + 1] = src[x * 4 + 1]; dst[x * 4 + 2] = uint8_t(src[x * 4 + 2] >> 1); dst[x * 4 + 3] = 127; }
        break;
    }
}
}
