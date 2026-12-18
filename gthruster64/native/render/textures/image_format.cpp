#include "image_format.h"

#include <algorithm>

namespace g64tex {
namespace {

constexpr FormatInfo kFormats[] = {
    {"RGBA8888", 4, 1, true},          {"ABGR8888", 4, 1, true},          {"RGB888", 3, 1, true},
    {"BGR888", 3, 1, true},            {"RGB565", 2, 1, true},            {"I8", 1, 1, true},
    {"IA88", 2, 1, true},              {"P8", 1, 1, false},               {"A8", 1, 1, true},
    {"RGB888_BLUESCREEN", 3, 1, true}, {"BGR888_BLUESCREEN", 3, 1, true}, {"ARGB8888", 4, 1, true},
    {"BGRA8888", 4, 1, true},          {"DXT1", 8, 4, true},              {"DXT3", 16, 4, true},
    {"DXT5", 16, 4, true},             {"BGRX8888", 4, 1, true},          {"BGR565", 2, 1, true},
    {"BGRX5551", 2, 1, true},          {"BGRA4444", 2, 1, true},          {"DXT1_ONEBITALPHA", 8, 4, true},
    {"BGRA5551", 2, 1, true},          {"UV88", 2, 1, true},              {"UVWQ8888", 4, 1, true},
    {"RGBA16161616F", 8, 1, true},     {"RGBA16161616", 8, 1, true},      {"UVLX8888", 4, 1, true},
    {"R32F", 4, 1, true},              {"RGB323232F", 12, 1, true},       {"RGBA32323232F", 16, 1, true},
    {"NV_DST16", 2, 1, false},         {"NV_DST24", 4, 1, false},         {"NV_INTZ", 4, 1, false},
    {"NV_RAWZ", 4, 1, false},          {"ATI_DST16", 2, 1, false},        {"ATI_DST24", 4, 1, false},
    {"NV_NULL", 0, 1, false},          {"ATI2N", 16, 4, true},            {"ATI1N", 8, 4, true},
};
static_assert(sizeof kFormats / sizeof kFormats[0] == static_cast<size_t>(ImageFormat::Count));

}   // namespace

const FormatInfo* GetFormatInfo(ImageFormat format) {
    const int32_t index = static_cast<int32_t>(format);
    if (index < 0 || index >= static_cast<int32_t>(ImageFormat::Count)) return nullptr;
    return &kFormats[index];
}

uint64_t ImageBytes(ImageFormat format, uint32_t width, uint32_t height, uint32_t depth) {
    const FormatInfo* info = GetFormatInfo(format);
    if (!info) return 0;
    const uint64_t block = info->blockSize;
    const uint64_t columns = (width + block - 1) / block;
    const uint64_t rows = (height + block - 1) / block;
    return columns * rows * info->bytes * depth;
}

int FullMipCount(uint32_t width, uint32_t height, uint32_t depth) {
    uint32_t largest = std::max({width, height, depth, 1u});
    int count = 1;
    while (largest > 1) {
        largest >>= 1;
        count++;
    }
    return count;
}

}   // namespace g64tex
