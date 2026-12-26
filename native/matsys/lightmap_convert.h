// The conversion of a float lightmap texel to the pixel of a lightmap page, as the stock CMatLightmaps does it
// (materialsystem.dll sha256 2f26f006...e788: the LDR writer at RVA 0x2E0F0, the integer HDR writer at 0x2DB90, the
// float HDR writer at 0x2D8E0, the table builder at 0x3B4F0 and the float to half conversion at 0x2EA30).
//
// A page is RGBA8888 without HDR, RGBA16161616 with integer HDR and RGBA16161616F with float HDR (0x28DB0).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace g64ms {

enum class LightmapFormat { Ldr, HdrInteger, HdrFloat };

constexpr size_t LightmapTexelBytes(LightmapFormat format) { return format == LightmapFormat::Ldr ? 4 : 8; }

// Stock's float to half: clamped to +-65504 and truncated, not rounded.
uint16_t LightmapFloatToHalf(float value);

class LightmapEncoder {
public:
    // The gamma of the LDR table (mat_monitorgamma, 1 with a linear frame buffer) and the overbright setting (2 halves the
    // table: a light value of 2 is the page's full brightness).
    explicit LightmapEncoder(float monitorGamma = 2.2f, int overbright = 2);

    // Writes the texel for `rgba` (linear light, 4 floats) in `format`: LightmapTexelBytes(format) bytes.
    void encode(LightmapFormat format, const float rgba[4], uint8_t* out) const;

    // A block of `width` by `height` texels (4 floats each) into `out`, `rowBytes` per row. With the three bump images the block
    // is four images side by side, the base then the bumps. Each bump channel is scaled so the average of the three bumps is the
    // base's value; in LDR the three bump colours are then fitted to the displayable range the way stock does it (the excess of
    // a too bright one is shared with the others), and the alpha of all four images is the base's.
    void encodeBlock(LightmapFormat format, int width, int height, const float* image, const float* bump1, const float* bump2,
                     const float* bump3, uint8_t* out, size_t rowBytes) const;

    // The table the LDR path reads: for light i / 1024, the corrected value 0..1 (stock 0x1820EABE0).
    float tableValue(int index) const { return table_[static_cast<size_t>(index)]; }

private:
    void encodeLdrRow(int width, const float* image, uint8_t* out) const;
    // The four images of a row of bumped texels: the base, then the three bumps, `imageStride` bytes apart.
    void encodeBumpedLdrRow(int width, const float* image, const float* const bumps[3], uint8_t* out, size_t imageStride) const;
    // The bytes of three table entries, red lowest.
    uint32_t tableColour(int red, int green, int blue) const;

    std::vector<float> table_;
    std::vector<uint8_t> tableBytes_;   // the same as the bytes of a page
};

}   // namespace g64ms
