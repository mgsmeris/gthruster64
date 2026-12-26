#include "lightmap_convert.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <emmintrin.h>

namespace g64ms {

namespace {

constexpr int kTableSize = 4096;
constexpr int kTableLastIndex = 0xFFB;          // the stock clamp of the unbumped writer, a few entries short of the end
constexpr int kBumpedTableLastIndex = 0xFFF;    // the bumped writer reaches the end
constexpr float kTableSteps = 1024.0f;          // table entries per unit of light
constexpr float kMinGamma = 1.8f, kMaxGamma = 3.0f;
constexpr float kIntegerHdrScale = 4096.0f;     // linear light to the 16-bit integer page
constexpr float kIntegerHdrAlphaScale = 65536.0f;
constexpr float kMaxChannel16 = 65535.0f;
constexpr float kMaxHalf = 65504.0f;
constexpr float kThird = 0.33333334f;

uint16_t clampedFixed(float value, float scale) {
    return static_cast<uint16_t>(static_cast<int>(std::clamp(value * scale, 0.0f, kMaxChannel16)));
}

void storeShort(uint8_t* out, size_t index, uint16_t value) { std::memcpy(out + index * sizeof value, &value, sizeof value); }

// An integer HDR texel, all four channels at once: clampedFixed of the colour at kIntegerHdrScale, of the alpha at its own scale.
void storeIntegerHdr(uint8_t* out, __m128 rgba) {
    const __m128 scale = _mm_setr_ps(kIntegerHdrScale, kIntegerHdrScale, kIntegerHdrScale, kIntegerHdrAlphaScale);
    const __m128 clamped = _mm_min_ps(_mm_max_ps(_mm_mul_ps(rgba, scale), _mm_setzero_ps()), _mm_set1_ps(kMaxChannel16));
    // SSE2 packs signed values only: shifted down by half the range, packed, and shifted back.
    const __m128i centred = _mm_sub_epi32(_mm_cvttps_epi32(clamped), _mm_set1_epi32(0x8000));
    const __m128i packed = _mm_add_epi16(_mm_packs_epi32(centred, centred), _mm_set1_epi16(static_cast<short>(0x8000)));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out), packed);
}

void encodeIntegerHdrRow(int width, const float* image, uint8_t* out) {
    for (int x = 0; x < width; ++x) storeIntegerHdr(out + static_cast<size_t>(x) * 8, _mm_loadu_ps(image + static_cast<size_t>(x) * 4));
}

// The base and the three bumps, the images `imageStride` bytes apart: the arithmetic of encodeBumpedFloatHdrRow.
void encodeBumpedIntegerHdrRow(int width, const float* image, const float* const bumps[3], uint8_t* out, size_t imageStride) {
    const __m128 third = _mm_set1_ps(kThird);
    const __m128 alphaLane = _mm_castsi128_ps(_mm_setr_epi32(0, 0, 0, -1));
    for (int x = 0; x < width; ++x) {
        const size_t texel = static_cast<size_t>(x) * 4;
        uint8_t* pixel = out + static_cast<size_t>(x) * 8;
        const __m128 base = _mm_loadu_ps(image + texel);
        const __m128 light[3] = {_mm_loadu_ps(bumps[0] + texel), _mm_loadu_ps(bumps[1] + texel), _mm_loadu_ps(bumps[2] + texel)};
        const __m128 average = _mm_mul_ps(_mm_add_ps(_mm_add_ps(light[0], light[1]), light[2]), third);
        const __m128 scale = _mm_and_ps(_mm_div_ps(base, average), _mm_cmpneq_ps(average, _mm_setzero_ps()));
        const __m128 baseAlpha = _mm_and_ps(alphaLane, base);
        storeIntegerHdr(pixel, base);
        for (int direction = 0; direction < 3; ++direction)
            storeIntegerHdr(pixel + imageStride * (direction + 1), _mm_or_ps(_mm_andnot_ps(alphaLane, _mm_mul_ps(light[direction], scale)), baseAlpha));
    }
}

}   // namespace

uint16_t LightmapFloatToHalf(float value) {
    value = std::clamp(value, -kMaxHalf, kMaxHalf);
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000);
    const int exponent = static_cast<int>((bits >> 23) & 0xFF) - 127;
    const uint32_t mantissa = bits & 0x7FFFFF;
    if (exponent < -24) return sign;                                        // below the smallest denormal (and zero)
    if (exponent < -14) return static_cast<uint16_t>(sign | ((mantissa | 0x800000) >> (-exponent - 1)));   // denormal, truncated
    return static_cast<uint16_t>(sign | ((exponent + 15) << 10) | (mantissa >> 13));
}

namespace {

void encodeFloatHdrRow(int width, const float* image, uint8_t* out) {
    for (size_t channel = 0; channel < static_cast<size_t>(width) * 4; ++channel) storeShort(out, channel, LightmapFloatToHalf(image[channel]));
}

// The base and the three bumps, the images `imageStride` bytes apart. Each channel of a bump times the light of the base over the bumps' average.
void encodeBumpedFloatHdrRow(int width, const float* image, const float* const bumps[3], uint8_t* out, size_t imageStride) {
    encodeFloatHdrRow(width, image, out);
    for (int x = 0; x < width; ++x) {
        const size_t texel = static_cast<size_t>(x) * 4;
        const float* base = image + texel;
        float scale[3];
        for (size_t channel = 0; channel < 3; ++channel) {
            const float average = (bumps[0][texel + channel] + bumps[1][texel + channel] + bumps[2][texel + channel]) * kThird;
            scale[channel] = average != 0.0f ? base[channel] / average : 0.0f;
        }
        for (int direction = 0; direction < 3; ++direction) {
            const float* bump = bumps[direction] + texel;
            const float scaled[4] = {bump[0] * scale[0], bump[1] * scale[1], bump[2] * scale[2], base[3]};
            encodeFloatHdrRow(1, scaled, out + static_cast<size_t>(x) * 8 + imageStride * (direction + 1));
        }
    }
}

}   // namespace

LightmapEncoder::LightmapEncoder(float monitorGamma, int overbright) : table_(kTableSize), tableBytes_(kTableSize) {
    const float gamma = std::clamp(monitorGamma, kMinGamma, kMaxGamma);
    const float factor = overbright == 2 ? 0.5f : overbright == 4 ? 0.25f : 1.0f;
    for (int i = 0; i < kTableSize; ++i) {
        const float corrected = std::pow(static_cast<float>(i) / kTableSteps, 1.0f / gamma);
        table_[static_cast<size_t>(i)] = (std::min)(corrected * factor, 1.0f);
        tableBytes_[static_cast<size_t>(i)] = static_cast<uint8_t>(std::lrintf(table_[static_cast<size_t>(i)] * 255.0f));
    }
}

void LightmapEncoder::encode(LightmapFormat format, const float rgba[4], uint8_t* out) const {
    switch (format) {
    case LightmapFormat::Ldr:
        encodeLdrRow(1, rgba, out);
        break;
    case LightmapFormat::HdrInteger:
        for (int channel = 0; channel < 3; ++channel) storeShort(out, static_cast<size_t>(channel), clampedFixed(rgba[channel], kIntegerHdrScale));
        storeShort(out, 3, clampedFixed(rgba[3], kIntegerHdrAlphaScale));
        break;
    case LightmapFormat::HdrFloat:
        encodeFloatHdrRow(1, rgba, out);
        break;
    }
}

void LightmapEncoder::encodeBlock(LightmapFormat format, int width, int height, const float* image, const float* bump1, const float* bump2,
                                  const float* bump3, uint8_t* out, size_t rowBytes) const {
    const size_t texelBytes = LightmapTexelBytes(format);
    const bool bumped = bump1 && bump2 && bump3;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = out + static_cast<size_t>(y) * rowBytes;
        const size_t first = static_cast<size_t>(y) * width * 4;
        if (!bumped) {
            if (format == LightmapFormat::Ldr) encodeLdrRow(width, image + first, row);
            else if (format == LightmapFormat::HdrInteger) encodeIntegerHdrRow(width, image + first, row);
            else encodeFloatHdrRow(width, image + first, row);
            continue;
        }
        const float* const bumps[3] = {bump1 + first, bump2 + first, bump3 + first};
        const size_t imageStride = static_cast<size_t>(width) * texelBytes;
        if (format == LightmapFormat::Ldr) encodeBumpedLdrRow(width, image + first, bumps, row, imageStride);
        else if (format == LightmapFormat::HdrInteger) encodeBumpedIntegerHdrRow(width, image + first, bumps, row, imageStride);
        else encodeBumpedFloatHdrRow(width, image + first, bumps, row, imageStride);
    }
}

namespace {

// Of the first three channels, in the order the stock code compares them (it decides what a NaN gives).
float largest(__m128 colour) {
    alignas(16) float channel[4];
    _mm_store_ps(channel, colour);
    return (std::max)({channel[1], channel[2], channel[0]});
}

// Takes the part of `colour` above 1 off it and gives half of it to each of the other two colours.
void shareExcess(__m128& colour, __m128& first, __m128& second) {
    const float peak = largest(colour);
    if (!(peak > 1.0f)) return;
    const __m128 part = _mm_mul_ps(_mm_set1_ps((peak - 1.0f) / peak), colour);
    const __m128 half = _mm_mul_ps(part, _mm_set1_ps(0.5f));
    colour = _mm_sub_ps(colour, part);
    first = _mm_add_ps(first, half);
    second = _mm_add_ps(second, half);
}

struct BumpOrder {
    int brightest = 0, middle = 0, dimmest = 0;
};

// The stock ranking of the three bumps by their largest channel, ties included.
BumpOrder rankBumps(const float (&peak)[3]) {
    BumpOrder order;
    if (peak[0] < peak[1] || peak[1] < peak[2]) order.middle = 0; else { order.middle = 1; order.dimmest = 2; }
    if (peak[2] <= peak[0] && peak[1] <= peak[2]) { order.middle = 2; order.dimmest = 1; }
    if (peak[1] < peak[0] || peak[0] < peak[2]) order.brightest = 0; else order = {1, 0, 2};
    if (peak[0] <= peak[2]) {
        if (peak[2] <= peak[1]) order = {1, 2, 0};
        if (peak[1] <= peak[0]) order = {2, 0, 1};
    }
    if (peak[1] <= peak[2] && peak[0] <= peak[1]) order = {2, 1, 0};
    return order;
}

// Fits three bump colours of which a channel is above 1 to the displayable range.
void fitBumps(__m128 (&colour)[3]) {
    const float peak[3] = {largest(colour[0]), largest(colour[1]), largest(colour[2])};
    const BumpOrder order = rankBumps(peak);
    shareExcess(colour[order.brightest], colour[order.middle], colour[order.dimmest]);
    shareExcess(colour[order.middle], colour[order.dimmest], colour[order.brightest]);
    shareExcess(colour[order.dimmest], colour[order.brightest], colour[order.middle]);
    for (__m128& bump : colour)
        if (const float top = largest(bump); top > 1.0f) bump = _mm_mul_ps(bump, _mm_set1_ps(1.0f / top));
}

// The table entries of the first three channels, as 16-bit lanes. A NaN and what no integer holds become INT_MIN, so entry 0.
__m128i tableIndices(__m128 rgba, int last) {
    const __m128i steps = _mm_cvtps_epi32(_mm_mul_ps(rgba, _mm_set1_ps(kTableSteps)));
    const __m128i packed = _mm_packs_epi32(steps, steps);
    return _mm_max_epi16(_mm_min_epi16(packed, _mm_set1_epi16(static_cast<short>(last))), _mm_setzero_si128());
}

// Four channels of 0 to 1 as bytes; a value outside them keeps its low byte, as a plain conversion does.
uint32_t toBytes(__m128 rgba) {
    const __m128i wide = _mm_and_si128(_mm_cvtps_epi32(_mm_mul_ps(rgba, _mm_set1_ps(255.0f))), _mm_set1_epi32(0xFF));
    const __m128i words = _mm_packs_epi32(wide, wide);
    return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(words, words)));
}

uint32_t alphaByte(const float* rgba) { return toBytes(_mm_load_ss(rgba + 3)) << 24; }

void storeTexel(uint8_t* out, uint32_t texel) { std::memcpy(out, &texel, sizeof texel); }

}   // namespace

uint32_t LightmapEncoder::tableColour(int red, int green, int blue) const {
    return static_cast<uint32_t>(tableBytes_[static_cast<size_t>(red)]) | static_cast<uint32_t>(tableBytes_[static_cast<size_t>(green)]) << 8 |
           static_cast<uint32_t>(tableBytes_[static_cast<size_t>(blue)]) << 16;
}

void LightmapEncoder::encodeLdrRow(int width, const float* image, uint8_t* out) const {
    for (int x = 0; x < width; ++x, image += 4, out += 4) {
        const __m128i index = tableIndices(_mm_loadu_ps(image), kTableLastIndex);
        storeTexel(out, tableColour(_mm_extract_epi16(index, 0), _mm_extract_epi16(index, 1), _mm_extract_epi16(index, 2)) | alphaByte(image));
    }
}

void LightmapEncoder::encodeBumpedLdrRow(int width, const float* image, const float* const bumps[3], uint8_t* out, size_t imageStride) const {
    const __m128 third = _mm_set1_ps(kThird), one = _mm_set1_ps(1.0f);
    const __m128 colourLanes = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    for (int x = 0; x < width; ++x) {
        const size_t texel = static_cast<size_t>(x) * 4;
        uint8_t* pixel = out + texel;
        const __m128i index = tableIndices(_mm_loadu_ps(image + texel), kBumpedTableLastIndex);
        const int red = _mm_extract_epi16(index, 0), green = _mm_extract_epi16(index, 1), blue = _mm_extract_epi16(index, 2);
        const __m128 light = _mm_setr_ps(table_[static_cast<size_t>(red)], table_[static_cast<size_t>(green)], table_[static_cast<size_t>(blue)], 0.0f);
        __m128 colour[3] = {_mm_loadu_ps(bumps[0] + texel), _mm_loadu_ps(bumps[1] + texel), _mm_loadu_ps(bumps[2] + texel)};
        const __m128 average = _mm_mul_ps(_mm_add_ps(_mm_add_ps(colour[0], colour[1]), colour[2]), third);
        const __m128 scale = _mm_and_ps(_mm_div_ps(light, average), _mm_cmpneq_ps(average, _mm_setzero_ps()));
        int tooBright = 0;
        for (__m128& bump : colour) {
            bump = _mm_and_ps(_mm_mul_ps(bump, scale), colourLanes);
            tooBright |= _mm_movemask_ps(_mm_cmpgt_ps(bump, one));
        }
        if (tooBright) fitBumps(colour);
        const uint32_t alpha = alphaByte(image + texel);
        storeTexel(pixel, tableColour(red, green, blue) | alpha);
        for (int direction = 0; direction < 3; ++direction)   // in this order of the operands a NaN stays one, and gives 0
            storeTexel(pixel + imageStride * (direction + 1), toBytes(_mm_max_ps(_mm_setzero_ps(), colour[direction])) | alpha);
    }
}

}   // namespace g64ms
