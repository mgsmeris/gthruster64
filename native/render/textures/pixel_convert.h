// What the GPU gets for each VTF image format, and the pixel work between the two.
//
// D3D12 has no format for many of Valve's (24-bit, 16-bit colour, luminance). Where a format
// differs from a DXGI one only by channel order, a shader-view swizzle does the job at no cost;
// the others are widened on the worker that decodes the mip, to 8-bit BGRA or BGRX. Widening
// luminance and 16-bit colour is also what keeps sRGB reads possible: DXGI has no sRGB view
// for them, and Direct3D 9 applied the sRGB curve to all of them.
#pragma once
#include "image_format.h"

#include <d3d12.h>
#include <cstddef>
#include <cstdint>

namespace g64tex {

enum class Convert : uint8_t {
    None,
    Rgb888ToBgrx,
    Bgr888ToBgrx,
    Rgb565ToBgrx,
    Bgr565ToBgrx,
    Bgrx5551ToBgrx,
    Bgra5551ToBgra,
    Bgra4444ToBgra,
    I8ToBgrx,
    Ia88ToBgra,
    Rgb888BluescreenToBgra,
    Bgr888BluescreenToBgra,
    Uvlx8888ToSnorm,
    Rgb32FToRgba32F,
};

struct GpuFormat {
    DXGI_FORMAT resource = DXGI_FORMAT_UNKNOWN;   // the texture's format: typeless where an sRGB view exists
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;       // the linear shader view
    DXGI_FORMAT viewSrgb = DXGI_FORMAT_UNKNOWN;   // the sRGB shader view, unknown where none exists
    uint32_t swizzle = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    uint8_t bytes = 0;        // per pixel, or per block
    uint8_t blockSize = 1;
    Convert convert = Convert::None;
};

// False for formats with no GPU path (palette, depth, null).
bool PlanGpuFormat(ImageFormat source, GpuFormat& plan);

inline uint32_t BlocksAcross(const GpuFormat& plan, uint32_t pixels) { return (pixels + plan.blockSize - 1) / plan.blockSize; }
inline uint64_t GpuRowBytes(const GpuFormat& plan, uint32_t width) { return uint64_t{BlocksAcross(plan, width)} * plan.bytes; }

// Writes the mip in the plan's format. `source` is the mip exactly as the file stores it
// (ImageBytes of it); rows of `destination` are `destinationRowPitch` bytes apart and slices
// (for volumes) `destinationSlicePitch`.
void ConvertToGpu(ImageFormat sourceFormat, const GpuFormat& plan, const uint8_t* source, uint32_t width, uint32_t height,
                  uint32_t depth, uint8_t* destination, size_t destinationRowPitch, size_t destinationSlicePitch);

// Pixels as float RGBA (width * height * depth * 4 floats), channels as the file defines
// them: a format without a channel gives 0 for colour and 1 for alpha. Block formats are
// decoded block by block. False for formats it cannot decode (palette, depth, null).
bool DecodeToRgbaF(ImageFormat format, const uint8_t* source, uint32_t width, uint32_t height, uint32_t depth, float* destination);

// The reverse for uncompressed formats; false for block formats and formats with no encoder.
bool EncodeFromRgbaF(ImageFormat format, const float* source, uint32_t width, uint32_t height, uint32_t depth, uint8_t* destination);

// Half float colours as stock keeps them for integer HDR (materialsystem 0x3C7B7: to RGBA16161616 at 4096 per unit, 0x614E0, and back,
// 0x61AD0): clamped to 0..16 and divided by 16. The shaders multiply what they read by 16 (ENV_MAP_SCALE). `bytes` is changed in place.
void ScaleHalvesToIntegerHdr(uint8_t* bytes, size_t length);

float HalfToFloat(uint16_t half);
uint16_t FloatToHalf(float value);

}   // namespace g64tex
