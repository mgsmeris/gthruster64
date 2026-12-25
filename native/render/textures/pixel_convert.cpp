#include "pixel_convert.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace g64tex {
namespace {

constexpr uint32_t Mapping(int r, int g, int b, int a) { return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(r, g, b, a); }
constexpr int kZero = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
constexpr int kOne = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;

GpuFormat Make(DXGI_FORMAT resource, DXGI_FORMAT view, DXGI_FORMAT srgb, uint8_t bytes, uint8_t block = 1,
               uint32_t swizzle = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, Convert convert = Convert::None) {
    GpuFormat plan;
    plan.resource = resource;
    plan.view = view;
    plan.viewSrgb = srgb;
    plan.bytes = bytes;
    plan.blockSize = block;
    plan.swizzle = swizzle;
    plan.convert = convert;
    return plan;
}

GpuFormat Bgra(Convert convert = Convert::None) {
    return Make(DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4, 1,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, convert);
}
GpuFormat Bgrx(Convert convert = Convert::None) {
    return Make(DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, 4, 1,
                Mapping(0, 1, 2, kOne), convert);
}
GpuFormat Rgba(uint32_t swizzle = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
    return Make(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, 1, swizzle);
}

}   // namespace

bool PlanGpuFormat(ImageFormat source, GpuFormat& plan) {
    switch (source) {
        case ImageFormat::Rgba8888: plan = Rgba(); return true;
        case ImageFormat::Abgr8888: plan = Rgba(Mapping(3, 2, 1, 0)); return true;     // bytes A B G R
        case ImageFormat::Argb8888: plan = Rgba(Mapping(1, 2, 3, 0)); return true;     // bytes A R G B
        case ImageFormat::Bgra8888: plan = Bgra(); return true;
        case ImageFormat::Bgrx8888: plan = Bgrx(); return true;
        case ImageFormat::Rgb888: plan = Bgrx(Convert::Rgb888ToBgrx); return true;
        case ImageFormat::Bgr888: plan = Bgrx(Convert::Bgr888ToBgrx); return true;
        case ImageFormat::Rgb565: plan = Bgrx(Convert::Rgb565ToBgrx); return true;
        case ImageFormat::Bgr565: plan = Bgrx(Convert::Bgr565ToBgrx); return true;
        case ImageFormat::Bgrx5551: plan = Bgrx(Convert::Bgrx5551ToBgrx); return true;
        case ImageFormat::I8: plan = Bgrx(Convert::I8ToBgrx); return true;
        case ImageFormat::Bgra5551: plan = Bgra(Convert::Bgra5551ToBgra); return true;
        case ImageFormat::Bgra4444: plan = Bgra(Convert::Bgra4444ToBgra); return true;
        case ImageFormat::Ia88: plan = Bgra(Convert::Ia88ToBgra); return true;
        case ImageFormat::Rgb888Bluescreen: plan = Bgra(Convert::Rgb888BluescreenToBgra); return true;
        case ImageFormat::Bgr888Bluescreen: plan = Bgra(Convert::Bgr888BluescreenToBgra); return true;
        case ImageFormat::A8:
            plan = Make(DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_UNKNOWN, 1);
            return true;
        case ImageFormat::Uv88:   // reads (u, v, 1, 1)
            plan = Make(DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_UNKNOWN, 2, 1, Mapping(0, 1, kOne, kOne));
            return true;
        case ImageFormat::Uvwq8888:
            plan = Make(DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_UNKNOWN, 4);
            return true;
        case ImageFormat::Uvlx8888:
            plan = Make(DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_UNKNOWN, 4, 1,
                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, Convert::Uvlx8888ToSnorm);
            return true;
        case ImageFormat::Rgba16161616F:
            plan = Make(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_UNKNOWN, 8);
            return true;
        case ImageFormat::Rgba16161616:
            plan = Make(DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_UNKNOWN, 8);
            return true;
        case ImageFormat::R32F:   // reads (r, 1, 1, 1)
            plan = Make(DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN, 4, 1, Mapping(0, kOne, kOne, kOne));
            return true;
        case ImageFormat::Rgb323232F:
            plan = Make(DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_UNKNOWN, 16, 1,
                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, Convert::Rgb32FToRgba32F);
            return true;
        case ImageFormat::Rgba32323232F:
            plan = Make(DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_UNKNOWN, 16);
            return true;
        case ImageFormat::Dxt1:
        case ImageFormat::Dxt1OneBitAlpha:
            plan = Make(DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB, 8, 4);
            return true;
        case ImageFormat::Dxt3:
            plan = Make(DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB, 16, 4);
            return true;
        case ImageFormat::Dxt5:
            plan = Make(DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB, 16, 4);
            return true;
        case ImageFormat::Ati1n:
            plan = Make(DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_UNKNOWN, 8, 4);
            return true;
        case ImageFormat::Ati2n:   // Direct3D 9's ATI2 read (second block, first block, 1, 1)
            plan = Make(DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_UNKNOWN, 16, 4, Mapping(1, 0, kOne, kOne));
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------- 5/6/4-bit expansion

namespace {

uint8_t expand5(uint32_t v) { return static_cast<uint8_t>((v * 255 + 15) / 31); }
uint8_t expand6(uint32_t v) { return static_cast<uint8_t>((v * 255 + 31) / 63); }
uint8_t expand4(uint32_t v) { return static_cast<uint8_t>(v * 17); }

uint16_t load16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

// One converted pixel: B, G, R, A.
struct Bgra8 {
    uint8_t b, g, r, a;
};

Bgra8 pixelFrom(Convert convert, const uint8_t* p) {
    switch (convert) {
        case Convert::Rgb888ToBgrx: return {p[2], p[1], p[0], 255};
        case Convert::Bgr888ToBgrx: return {p[0], p[1], p[2], 255};
        case Convert::Rgb888BluescreenToBgra: return {p[2], p[1], p[0], static_cast<uint8_t>(p[0] == 0 && p[1] == 0 && p[2] == 255 ? 0 : 255)};
        case Convert::Bgr888BluescreenToBgra: return {p[0], p[1], p[2], static_cast<uint8_t>(p[0] == 255 && p[1] == 0 && p[2] == 0 ? 0 : 255)};
        case Convert::Rgb565ToBgrx: {   // R in the low bits
            const uint32_t v = load16(p);
            return {expand5(v >> 11), expand6((v >> 5) & 63), expand5(v & 31), 255};
        }
        case Convert::Bgr565ToBgrx: {   // R in the high bits (Direct3D's R5G6B5)
            const uint32_t v = load16(p);
            return {expand5(v & 31), expand6((v >> 5) & 63), expand5(v >> 11), 255};
        }
        case Convert::Bgrx5551ToBgrx: {
            const uint32_t v = load16(p);
            return {expand5(v & 31), expand5((v >> 5) & 31), expand5((v >> 10) & 31), 255};
        }
        case Convert::Bgra5551ToBgra: {
            const uint32_t v = load16(p);
            return {expand5(v & 31), expand5((v >> 5) & 31), expand5((v >> 10) & 31), static_cast<uint8_t>((v >> 15) ? 255 : 0)};
        }
        case Convert::Bgra4444ToBgra: {
            const uint32_t v = load16(p);
            return {expand4(v & 15), expand4((v >> 4) & 15), expand4((v >> 8) & 15), expand4(v >> 12)};
        }
        case Convert::I8ToBgrx: return {p[0], p[0], p[0], 255};
        case Convert::Ia88ToBgra: return {p[0], p[0], p[0], p[1]};
        default: return {0, 0, 0, 255};
    }
}

size_t sourceBytesPerPixel(Convert convert) {
    switch (convert) {
        case Convert::Rgb888ToBgrx: case Convert::Bgr888ToBgrx: case Convert::Rgb888BluescreenToBgra:
        case Convert::Bgr888BluescreenToBgra: return 3;
        case Convert::Rgb565ToBgrx: case Convert::Bgr565ToBgrx: case Convert::Bgrx5551ToBgrx: case Convert::Bgra5551ToBgra:
        case Convert::Bgra4444ToBgra: case Convert::Ia88ToBgra: return 2;
        case Convert::I8ToBgrx: return 1;
        case Convert::Uvlx8888ToSnorm: return 4;
        case Convert::Rgb32FToRgba32F: return 12;
        default: return 0;
    }
}

}   // namespace

void ConvertToGpu(ImageFormat sourceFormat, const GpuFormat& plan, const uint8_t* source, uint32_t width, uint32_t height,
                  uint32_t depth, uint8_t* destination, size_t destinationRowPitch, size_t destinationSlicePitch) {
    const uint32_t rows = BlocksAcross(plan, height);
    const size_t destinationRowBytes = static_cast<size_t>(GpuRowBytes(plan, width));
    const FormatInfo* sourceInfo = GetFormatInfo(sourceFormat);
    const size_t sourceRowBytes = static_cast<size_t>(uint64_t{BlocksAcross(plan, width)} * sourceInfo->bytes);
    const uint32_t columns = BlocksAcross(plan, width);

    for (uint32_t z = 0; z < depth; z++) {
        for (uint32_t row = 0; row < rows; row++) {
            const uint8_t* in = source + (size_t{z} * rows + row) * sourceRowBytes;
            uint8_t* out = destination + z * destinationSlicePitch + row * destinationRowPitch;
            switch (plan.convert) {
                case Convert::None:
                    std::memcpy(out, in, destinationRowBytes);
                    break;
                case Convert::Uvlx8888ToSnorm:   // X8L8V8U8: luminance is unsigned, so it is halved into the signed range
                    for (uint32_t x = 0; x < columns; x++) {
                        out[4 * x] = in[4 * x];
                        out[4 * x + 1] = in[4 * x + 1];
                        out[4 * x + 2] = static_cast<uint8_t>(in[4 * x + 2] >> 1);
                        out[4 * x + 3] = 127;
                    }
                    break;
                case Convert::Rgb32FToRgba32F: {
                    const float one = 1.0f;
                    for (uint32_t x = 0; x < columns; x++) {
                        std::memcpy(out + 16 * x, in + 12 * x, 12);
                        std::memcpy(out + 16 * x + 12, &one, 4);
                    }
                    break;
                }
                default: {
                    const size_t step = sourceBytesPerPixel(plan.convert);
                    for (uint32_t x = 0; x < columns; x++) {
                        const Bgra8 pixel = pixelFrom(plan.convert, in + step * x);
                        out[4 * x] = pixel.b;
                        out[4 * x + 1] = pixel.g;
                        out[4 * x + 2] = pixel.r;
                        out[4 * x + 3] = pixel.a;
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------- half floats

float HalfToFloat(uint16_t half) {
    const uint32_t sign = (half & 0x8000u) << 16;
    const uint32_t exponent = (half >> 10) & 31;
    const uint32_t mantissa = half & 1023;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {   // a subnormal half is a normal float
            uint32_t shifted = mantissa;
            int e = -1;
            do {
                e++;
                shifted <<= 1;
            } while (!(shifted & 1024));
            bits = sign | (static_cast<uint32_t>(127 - 15 - e) << 23) | ((shifted & 1023) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float result;
    std::memcpy(&result, &bits, sizeof result);
    return result;
}

uint16_t FloatToHalf(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000);
    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 255) - 127 + 15;
    uint32_t mantissa = bits & 0x7FFFFF;
    if (((bits >> 23) & 255) == 255) return static_cast<uint16_t>(sign | 0x7C00 | (mantissa ? 0x200 : 0));
    if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7C00);
    if (exponent <= 0) {
        if (exponent < -10) return sign;
        mantissa |= 0x800000;
        const int shift = 14 - exponent;
        const uint32_t rounded = (mantissa >> shift) + ((mantissa >> (shift - 1)) & 1);
        return static_cast<uint16_t>(sign | rounded);
    }
    const uint32_t rounded = (static_cast<uint32_t>(exponent) << 10) | (mantissa >> 13);
    return static_cast<uint16_t>(sign | (rounded + ((mantissa >> 12) & 1)));
}

namespace {

// The integer HDR half of every half: 16 bits at 4096 per unit, cut off at both ends (NaN gives 0), then back to a half of
// 1/65536 per step. Both conversions drop the bits that do not fit, as stock's do.
std::vector<uint16_t> makeIntegerHdrHalves() {
    constexpr float kStepsPerUnit = 4096.0f, kLargestStep = 65535.0f, kUnitsPerStep = 1.0f / 65536.0f;
    std::vector<uint16_t> halves(1u << 16);
    for (uint32_t half = 0; half < halves.size(); half++) {
        const float steps = HalfToFloat(static_cast<uint16_t>(half)) * kStepsPerUnit;
        const float kept = steps > 0.0f ? std::trunc(std::min(steps, kLargestStep)) * kUnitsPerStep : 0.0f;
        uint16_t nearest = FloatToHalf(kept);
        if (HalfToFloat(nearest) > kept) nearest--;
        halves[half] = nearest;
    }
    return halves;
}

}   // namespace

void ScaleHalvesToIntegerHdr(uint8_t* bytes, size_t length) {
    static const std::vector<uint16_t> kScaled = makeIntegerHdrHalves();
    for (size_t at = 0; at + sizeof(uint16_t) <= length; at += sizeof(uint16_t)) {
        uint16_t half;
        std::memcpy(&half, bytes + at, sizeof half);
        std::memcpy(bytes + at, &kScaled[half], sizeof half);
    }
}

// ---------------------------------------------------------------- block decoders

namespace {

struct Rgba8 {
    uint8_t r, g, b, a;
};

// The four colours of a BC1/BC2/BC3 colour block.
void colourPalette(const uint8_t* block, bool allowTransparent, Rgba8 palette[4]) {
    const uint32_t c0 = load16(block), c1 = load16(block + 2);
    palette[0] = {expand5(c0 >> 11), expand6((c0 >> 5) & 63), expand5(c0 & 31), 255};
    palette[1] = {expand5(c1 >> 11), expand6((c1 >> 5) & 63), expand5(c1 & 31), 255};
    auto mix = [&](int weight0, int weight1, int divisor) {
        return Rgba8{static_cast<uint8_t>((palette[0].r * weight0 + palette[1].r * weight1) / divisor),
                     static_cast<uint8_t>((palette[0].g * weight0 + palette[1].g * weight1) / divisor),
                     static_cast<uint8_t>((palette[0].b * weight0 + palette[1].b * weight1) / divisor), 255};
    };
    if (c0 > c1 || !allowTransparent) {
        palette[2] = mix(2, 1, 3);
        palette[3] = mix(1, 2, 3);
    } else {
        palette[2] = mix(1, 1, 2);
        palette[3] = {0, 0, 0, 0};
    }
}

// The 8 values of a BC3 alpha block / BC4 channel, and the 3-bit index of texel i.
void channelPalette(const uint8_t* block, uint8_t palette[8]) {
    const int a0 = block[0], a1 = block[1];
    palette[0] = static_cast<uint8_t>(a0);
    palette[1] = static_cast<uint8_t>(a1);
    if (a0 > a1) {
        for (int i = 1; i < 7; i++) palette[1 + i] = static_cast<uint8_t>((a0 * (7 - i) + a1 * i) / 7);
    } else {
        for (int i = 1; i < 5; i++) palette[1 + i] = static_cast<uint8_t>((a0 * (5 - i) + a1 * i) / 5);
        palette[6] = 0;
        palette[7] = 255;
    }
}

uint32_t channelIndex(const uint8_t* block, int texel) {
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= uint64_t{block[2 + i]} << (8 * i);
    return static_cast<uint32_t>((bits >> (3 * texel)) & 7);
}

void decodeBlock(ImageFormat format, const uint8_t* block, Rgba8 texels[16]) {
    Rgba8 palette[4];
    switch (format) {
        case ImageFormat::Dxt1:
        case ImageFormat::Dxt1OneBitAlpha: {
            colourPalette(block, true, palette);
            for (int i = 0; i < 16; i++) texels[i] = palette[(block[4 + i / 4] >> (2 * (i % 4))) & 3];
            break;
        }
        case ImageFormat::Dxt3: {
            colourPalette(block + 8, false, palette);
            for (int i = 0; i < 16; i++) {
                texels[i] = palette[(block[12 + i / 4] >> (2 * (i % 4))) & 3];
                texels[i].a = expand4((block[i / 2] >> (4 * (i % 2))) & 15);
            }
            break;
        }
        case ImageFormat::Dxt5: {
            uint8_t alpha[8];
            channelPalette(block, alpha);
            colourPalette(block + 8, false, palette);
            for (int i = 0; i < 16; i++) {
                texels[i] = palette[(block[12 + i / 4] >> (2 * (i % 4))) & 3];
                texels[i].a = alpha[channelIndex(block, i)];
            }
            break;
        }
        case ImageFormat::Ati1n: {
            uint8_t red[8];
            channelPalette(block, red);
            for (int i = 0; i < 16; i++) texels[i] = {red[channelIndex(block, i)], 0, 0, 255};
            break;
        }
        default: {   // Ati2n: two channel blocks, red first
            uint8_t red[8], green[8];
            channelPalette(block, red);
            channelPalette(block + 8, green);
            for (int i = 0; i < 16; i++) texels[i] = {red[channelIndex(block, i)], green[channelIndex(block + 8, i)], 0, 255};
        }
    }
}

bool decodeBlocks(ImageFormat format, const uint8_t* source, uint32_t width, uint32_t height, uint32_t depth, float* destination) {
    const size_t blockBytes = GetFormatInfo(format)->bytes;
    const uint32_t columns = (width + 3) / 4, rows = (height + 3) / 4;
    for (uint32_t z = 0; z < depth; z++) {
        for (uint32_t by = 0; by < rows; by++) {
            for (uint32_t bx = 0; bx < columns; bx++) {
                Rgba8 texels[16];
                decodeBlock(format, source + ((size_t{z} * rows + by) * columns + bx) * blockBytes, texels);
                for (uint32_t i = 0; i < 16; i++) {
                    const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
                    if (x >= width || y >= height) continue;
                    float* out = destination + ((size_t{z} * height + y) * width + x) * 4;
                    out[0] = texels[i].r / 255.0f;
                    out[1] = texels[i].g / 255.0f;
                    out[2] = texels[i].b / 255.0f;
                    out[3] = texels[i].a / 255.0f;
                }
            }
        }
    }
    return true;
}

float snorm8(uint8_t v) { return std::max(static_cast<int8_t>(v) / 127.0f, -1.0f); }

// Decodes one pixel of an uncompressed format.
void decodePixel(ImageFormat format, const uint8_t* p, float out[4]) {
    constexpr float kUnit = 1.0f / 255.0f;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    switch (format) {
        case ImageFormat::Rgba8888: for (int i = 0; i < 4; i++) out[i] = p[i] * kUnit; break;
        case ImageFormat::Abgr8888: out[3] = p[0] * kUnit; out[2] = p[1] * kUnit; out[1] = p[2] * kUnit; out[0] = p[3] * kUnit; break;
        case ImageFormat::Argb8888: out[3] = p[0] * kUnit; out[0] = p[1] * kUnit; out[1] = p[2] * kUnit; out[2] = p[3] * kUnit; break;
        case ImageFormat::Bgra8888: out[2] = p[0] * kUnit; out[1] = p[1] * kUnit; out[0] = p[2] * kUnit; out[3] = p[3] * kUnit; break;
        case ImageFormat::Bgrx8888: out[2] = p[0] * kUnit; out[1] = p[1] * kUnit; out[0] = p[2] * kUnit; break;
        case ImageFormat::A8: out[3] = p[0] * kUnit; break;
        case ImageFormat::Uv88: out[0] = snorm8(p[0]); out[1] = snorm8(p[1]); break;
        case ImageFormat::Uvwq8888: for (int i = 0; i < 4; i++) out[i] = snorm8(p[i]); break;
        case ImageFormat::Uvlx8888: out[0] = snorm8(p[0]); out[1] = snorm8(p[1]); out[2] = (p[2] >> 1) / 127.0f; out[3] = 1; break;
        case ImageFormat::Rgba16161616F: for (int i = 0; i < 4; i++) out[i] = HalfToFloat(load16(p + 2 * i)); break;
        case ImageFormat::Rgba16161616: for (int i = 0; i < 4; i++) out[i] = load16(p + 2 * i) / 65535.0f; break;
        case ImageFormat::R32F: std::memcpy(out, p, 4); break;
        case ImageFormat::Rgb323232F: std::memcpy(out, p, 12); break;
        case ImageFormat::Rgba32323232F: std::memcpy(out, p, 16); break;
        default: {   // every format with a widening conversion
            GpuFormat plan;
            PlanGpuFormat(format, plan);
            const Bgra8 pixel = pixelFrom(plan.convert, p);
            out[0] = pixel.r * kUnit; out[1] = pixel.g * kUnit; out[2] = pixel.b * kUnit; out[3] = pixel.a * kUnit;
        }
    }
}

uint8_t unorm8(float v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }
uint8_t snormByte(float v) { return static_cast<uint8_t>(static_cast<int8_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 127.0f))); }

void encodePixel(ImageFormat format, const float* in, uint8_t* p) {
    switch (format) {
        case ImageFormat::Rgba8888: for (int i = 0; i < 4; i++) p[i] = unorm8(in[i]); break;
        case ImageFormat::Abgr8888: p[0] = unorm8(in[3]); p[1] = unorm8(in[2]); p[2] = unorm8(in[1]); p[3] = unorm8(in[0]); break;
        case ImageFormat::Argb8888: p[0] = unorm8(in[3]); p[1] = unorm8(in[0]); p[2] = unorm8(in[1]); p[3] = unorm8(in[2]); break;
        case ImageFormat::Bgra8888: p[0] = unorm8(in[2]); p[1] = unorm8(in[1]); p[2] = unorm8(in[0]); p[3] = unorm8(in[3]); break;
        case ImageFormat::Bgrx8888: p[0] = unorm8(in[2]); p[1] = unorm8(in[1]); p[2] = unorm8(in[0]); p[3] = 255; break;
        case ImageFormat::Rgb888: p[0] = unorm8(in[0]); p[1] = unorm8(in[1]); p[2] = unorm8(in[2]); break;
        case ImageFormat::Bgr888: p[0] = unorm8(in[2]); p[1] = unorm8(in[1]); p[2] = unorm8(in[0]); break;
        case ImageFormat::A8: p[0] = unorm8(in[3]); break;
        case ImageFormat::I8: p[0] = unorm8((in[0] + in[1] + in[2]) / 3.0f); break;
        case ImageFormat::Ia88: p[0] = unorm8((in[0] + in[1] + in[2]) / 3.0f); p[1] = unorm8(in[3]); break;
        case ImageFormat::Rgba16161616F:
            for (int i = 0; i < 4; i++) { const uint16_t h = FloatToHalf(in[i]); std::memcpy(p + 2 * i, &h, 2); }
            break;
        case ImageFormat::Rgba16161616:
            for (int i = 0; i < 4; i++) { const uint16_t v = static_cast<uint16_t>(std::lround(std::clamp(in[i], 0.0f, 1.0f) * 65535.0f)); std::memcpy(p + 2 * i, &v, 2); }
            break;
        case ImageFormat::R32F: std::memcpy(p, in, 4); break;
        case ImageFormat::Rgb323232F: std::memcpy(p, in, 12); break;
        case ImageFormat::Rgba32323232F: std::memcpy(p, in, 16); break;
        case ImageFormat::Uv88: p[0] = snormByte(in[0]); p[1] = snormByte(in[1]); break;
        case ImageFormat::Uvwq8888: for (int i = 0; i < 4; i++) p[i] = snormByte(in[i]); break;
        default: break;
    }
}

bool canEncode(ImageFormat format) {
    switch (format) {
        case ImageFormat::Rgba8888: case ImageFormat::Abgr8888: case ImageFormat::Argb8888: case ImageFormat::Bgra8888:
        case ImageFormat::Bgrx8888: case ImageFormat::Rgb888: case ImageFormat::Bgr888: case ImageFormat::A8: case ImageFormat::I8:
        case ImageFormat::Ia88: case ImageFormat::Rgba16161616F: case ImageFormat::Rgba16161616: case ImageFormat::R32F:
        case ImageFormat::Rgb323232F: case ImageFormat::Rgba32323232F: case ImageFormat::Uv88: case ImageFormat::Uvwq8888:
            return true;
        default:
            return false;
    }
}

}   // namespace

bool DecodeToRgbaF(ImageFormat format, const uint8_t* source, uint32_t width, uint32_t height, uint32_t depth, float* destination) {
    const FormatInfo* info = GetFormatInfo(format);
    if (!info || !info->inVtf || format == ImageFormat::P8) return false;
    if (info->blockSize > 1) return decodeBlocks(format, source, width, height, depth, destination);
    const size_t count = size_t{width} * height * depth;
    for (size_t i = 0; i < count; i++) decodePixel(format, source + i * info->bytes, destination + 4 * i);
    return true;
}

bool EncodeFromRgbaF(ImageFormat format, const float* source, uint32_t width, uint32_t height, uint32_t depth, uint8_t* destination) {
    if (!canEncode(format)) return false;
    const size_t bytes = GetFormatInfo(format)->bytes;
    const size_t count = size_t{width} * height * depth;
    for (size_t i = 0; i < count; i++) encodePixel(format, source + 4 * i, destination + i * bytes);
    return true;
}

}   // namespace g64tex
