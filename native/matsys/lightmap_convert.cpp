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

int roundToInt(float value) { return static_cast<int>(std::lrintf(value)); }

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

// The base and the three bumps, the images `imageStride` bytes apart: the arithmetic of encodeBumpedTexel.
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

LightmapEncoder::LightmapEncoder(float monitorGamma, int overbright) : table_(kTableSize) {
    const float gamma = std::clamp(monitorGamma, kMinGamma, kMaxGamma);
    const float factor = overbright == 2 ? 0.5f : overbright == 4 ? 0.25f : 1.0f;
    for (int i = 0; i < kTableSize; ++i) {
        const float corrected = std::pow(static_cast<float>(i) / kTableSteps, 1.0f / gamma);
        table_[static_cast<size_t>(i)] = (std::min)(corrected * factor, 1.0f);
    }
}

void LightmapEncoder::encode(LightmapFormat format, const float rgba[4], uint8_t* out) const {
    switch (format) {
    case LightmapFormat::Ldr:
        encodeLdr(rgba, out);
        break;
    case LightmapFormat::HdrInteger:
        for (int channel = 0; channel < 3; ++channel) storeShort(out, static_cast<size_t>(channel), clampedFixed(rgba[channel], kIntegerHdrScale));
        storeShort(out, 3, clampedFixed(rgba[3], kIntegerHdrAlphaScale));
        break;
    case LightmapFormat::HdrFloat:
        for (int channel = 0; channel < 4; ++channel) storeShort(out, static_cast<size_t>(channel), LightmapFloatToHalf(rgba[channel]));
        break;
    }
}

void LightmapEncoder::encodeBlock(LightmapFormat format, int width, int height, const float* image, const float* bump1, const float* bump2,
                                  const float* bump3, uint8_t* out, size_t rowBytes) const {
    const size_t texelBytes = LightmapTexelBytes(format);
    const bool bumped = bump1 && bump2 && bump3;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = out + static_cast<size_t>(y) * rowBytes;
        if (format == LightmapFormat::HdrInteger) {
            const size_t first = static_cast<size_t>(y) * width * 4;
            if (bumped) {
                const float* const bumps[3] = {bump1 + first, bump2 + first, bump3 + first};
                encodeBumpedIntegerHdrRow(width, image + first, bumps, row, static_cast<size_t>(width) * texelBytes);
            } else {
                encodeIntegerHdrRow(width, image + first, row);
            }
            continue;
        }
        for (int x = 0; x < width; ++x) {
            const size_t texel = (static_cast<size_t>(y) * width + x) * 4;
            uint8_t* pixel = row + static_cast<size_t>(x) * texelBytes;
            if (!bumped) {
                encode(format, image + texel, pixel);
                continue;
            }
            const float* bumps[3] = {bump1 + texel, bump2 + texel, bump3 + texel};
            const size_t imageStride = static_cast<size_t>(width) * texelBytes;
            encodeBumpedTexel(format, image + texel, bumps, pixel, imageStride);
        }
    }
}
// What the three bumps of a texel are made of: each channel of a bump times the light of the base over the bumps' average.
// `ordered` is the order the stock code settles the excess in (the brightest bump first).
void LightmapEncoder::encodeBumpedTexel(LightmapFormat format, const float* base, const float* const bumps[3], uint8_t* out, size_t imageStride) const {
    if (format == LightmapFormat::Ldr) return encodeBumpedLdr(base, bumps, out, imageStride);
    float scale[3];
    for (int channel = 0; channel < 3; ++channel) {
        const float average = (bumps[0][channel] + bumps[1][channel] + bumps[2][channel]) * kThird;
        scale[channel] = average != 0.0f ? base[channel] / average : 0.0f;
    }
    encode(format, base, out);
    for (int direction = 0; direction < 3; ++direction) {
        const float scaled[4] = {bumps[direction][0] * scale[0], bumps[direction][1] * scale[1], bumps[direction][2] * scale[2], base[3]};
        encode(format, scaled, out + imageStride * (direction + 1));
    }
}

namespace {

float largest(const float (&colour)[3]) { return (std::max)({colour[1], colour[2], colour[0]}); }

// Takes the part of `colour` above 1 off it and gives half of it to each of the other two colours.
void shareExcess(float (&colour)[3], float (&first)[3], float (&second)[3]) {
    const float peak = largest(colour);
    if (!(peak > 1.0f)) return;
    const float excess = (peak - 1.0f) / peak;
    for (int channel = 0; channel < 3; ++channel) {
        const float half = excess * colour[channel] * 0.5f;
        colour[channel] -= excess * colour[channel];
        first[channel] += half;
        second[channel] += half;
    }
}

}   // namespace

void LightmapEncoder::encodeBumpedLdr(const float* base, const float* const bumps[3], uint8_t* out, size_t imageStride) const {
    float light[3];
    for (int channel = 0; channel < 3; ++channel)
        light[channel] = table_[static_cast<size_t>(std::clamp(roundToInt(base[channel] * kTableSteps), 0, kBumpedTableLastIndex))];
    float scale[3];
    for (int channel = 0; channel < 3; ++channel) {
        const float average = (bumps[0][channel] + bumps[1][channel] + bumps[2][channel]) * kThird;
        scale[channel] = average != 0.0f ? light[channel] / average : 0.0f;
    }
    float colour[3][3];
    float peak[3];
    for (int direction = 0; direction < 3; ++direction) {
        for (int channel = 0; channel < 3; ++channel) colour[direction][channel] = bumps[direction][channel] * scale[channel];
        peak[direction] = largest(colour[direction]);
    }
    // the stock ranking of the three, ties included: brightest, middle, dimmest
    int middle = 0, dimmest = 0, brightest = 0;
    if (peak[0] < peak[1] || peak[1] < peak[2]) middle = 0; else { middle = 1; dimmest = 2; }
    if (peak[2] <= peak[0] && peak[1] <= peak[2]) { middle = 2; dimmest = 1; }
    if (peak[1] < peak[0] || peak[0] < peak[2]) brightest = 0; else { brightest = 1; middle = 0; dimmest = 2; }
    if (peak[0] <= peak[2]) {
        if (peak[2] <= peak[1]) { brightest = 1; dimmest = 0; middle = 2; }
        if (peak[1] <= peak[0]) { brightest = 2; middle = 0; dimmest = 1; }
    }
    if (peak[1] <= peak[2] && peak[0] <= peak[1]) { brightest = 2; dimmest = 0; middle = 1; }
    shareExcess(colour[brightest], colour[middle], colour[dimmest]);
    shareExcess(colour[middle], colour[dimmest], colour[brightest]);
    shareExcess(colour[dimmest], colour[brightest], colour[middle]);

    const uint8_t alpha = static_cast<uint8_t>(roundToInt(base[3] * 255.0f));
    uint8_t* pixel = out;
    for (int channel = 0; channel < 3; ++channel) pixel[channel] = static_cast<uint8_t>(roundToInt(light[channel] * 255.0f));
    pixel[3] = alpha;
    for (int direction = 0; direction < 3; ++direction) {
        float(&bump)[3] = colour[direction];
        const float top = largest(colour[direction]);
        if (top > 1.0f) {
            const float reciprocal = 1.0f / top;
            for (int channel = 0; channel < 3; ++channel) bump[channel] *= reciprocal;
        }
        pixel = out + imageStride * (direction + 1);
        for (int channel = 0; channel < 3; ++channel) pixel[channel] = static_cast<uint8_t>(roundToInt((std::max)(bump[channel], 0.0f) * 255.0f));
        pixel[3] = alpha;
    }
}

// A colour above full brightness keeps its hue: all channels are scaled by the largest.
void LightmapEncoder::encodeLdr(const float rgba[4], uint8_t* out) const {
    float colour[3];
    for (int channel = 0; channel < 3; ++channel)
        colour[channel] = table_[static_cast<size_t>(std::clamp(roundToInt(rgba[channel] * kTableSteps), 0, kTableLastIndex))];
    const float largest = (std::max)({colour[0], colour[1], colour[2]});
    if (largest > 1.0f) {
        const float reciprocal = 1.0f / largest;
        for (float& value : colour) value *= reciprocal;
    }
    for (int channel = 0; channel < 3; ++channel) out[channel] = static_cast<uint8_t>(roundToInt((std::max)(colour[channel], 0.0f) * 255.0f));
    out[3] = static_cast<uint8_t>(roundToInt(rgba[3] * 255.0f));
}

}   // namespace g64ms
