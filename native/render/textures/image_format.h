// The image formats a VTF file can carry and the size arithmetic that goes with them.
//
// The numbers are Valve's ImageFormat values: the VTF header stores them, so they cannot change.
#pragma once
#include <cstdint>

namespace g64tex {

enum class ImageFormat : int32_t {
    Unknown = -1,
    Rgba8888 = 0,
    Abgr8888,
    Rgb888,
    Bgr888,
    Rgb565,
    I8,
    Ia88,
    P8,
    A8,
    Rgb888Bluescreen,
    Bgr888Bluescreen,
    Argb8888,
    Bgra8888,
    Dxt1,
    Dxt3,
    Dxt5,
    Bgrx8888,
    Bgr565,
    Bgrx5551,
    Bgra4444,
    Dxt1OneBitAlpha,
    Bgra5551,
    Uv88,
    Uvwq8888,
    Rgba16161616F,
    Rgba16161616,
    Uvlx8888,
    R32F,
    Rgb323232F,
    Rgba32323232F,
    NvDst16,
    NvDst24,
    NvIntz,
    NvRawz,
    AtiDst16,
    AtiDst24,
    NvNull,
    Ati2n,
    Ati1n,
    Count
};

constexpr int kMaxMipLevels = 16;           // a VTF is at most 65535 pixels wide: 2^15 needs 16 levels
constexpr uint32_t kMaxDimension = 16384;   // the largest D3D12 texture; no Source content comes close

struct FormatInfo {
    const char* name;
    uint8_t bytes;       // per pixel, or per 4x4 block when blockSize is 4
    uint8_t blockSize;   // 1, or 4 for block compressed formats
    bool inVtf;          // a VTF file may carry it and we can read it
};

// Null for values outside the enum and for the render-target-only formats.
const FormatInfo* GetFormatInfo(ImageFormat format);

inline bool IsBlockCompressed(ImageFormat format) {
    const FormatInfo* info = GetFormatInfo(format);
    return info && info->blockSize > 1;
}

// The depth formats a render target can take. A render target of one is a depth buffer whatever depth it asks for, as
// stock shaderapidx9's CreateD3DTexture (0x18002BBAF) makes these D3DUSAGE_DEPTHSTENCIL: the client's flashlight shadow
// maps (_rt_ShadowDepthTexture_N) are such targets with MATERIAL_RT_DEPTH_NONE.
inline bool IsDepthFormat(ImageFormat format) {
    return format >= ImageFormat::NvDst16 && format <= ImageFormat::AtiDst24;
}

// Bytes of one image of `format`. Block formats round each side up to whole blocks, as Valve's
// GetMemRequired does. The result fits 64 bits for every size up to kMaxDimension cubed.
uint64_t ImageBytes(ImageFormat format, uint32_t width, uint32_t height, uint32_t depth);

inline uint32_t MipDimension(uint32_t base, int mip) {
    const uint32_t size = base >> mip;
    return size ? size : 1;
}

// Number of levels in a full chain down to one pixel.
int FullMipCount(uint32_t width, uint32_t height, uint32_t depth);

}   // namespace g64tex
