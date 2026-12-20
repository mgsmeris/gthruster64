// The signal of the HDR output (hdr_output.h): the PQ curve of ST 2084, BT.709 to BT.2020, the expansion of the scene
// and the output pass on one pixel as its shader computes it, and what a monitor's DXGI description says. No device
// objects, so the offline tests use it as it is. Included by hdr_output.h.
#pragma once
#include <windows.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace sa12
{
namespace hdr
{
// SMPTE ST 2084 (PQ): the signal for an absolute luminance, 10000 nits at full scale.
constexpr float PqMaxNits = 10000.0f;
constexpr double PqM1 = 2610.0 / 16384.0, PqM2 = 2523.0 / 4096.0 * 128.0;
constexpr double PqC1 = 3424.0 / 4096.0, PqC2 = 2413.0 / 4096.0 * 32.0, PqC3 = 2392.0 / 4096.0 * 32.0;

inline float PqEncode(float nits)
{
    const double y = std::pow((std::max)(double(nits), 0.0) / PqMaxNits, PqM1);
    return float(std::pow((PqC1 + PqC2 * y) / (1.0 + PqC3 * y), PqM2));
}

// Linear BT.709 to linear BT.2020, both with the D65 white point (ITU-R BT.2087, table 2). Rows give the BT.2020 channels.
constexpr float Bt709ToBt2020[3][3] = {
    { 0.6274040f, 0.3292820f, 0.0433136f },
    { 0.0690970f, 0.9195400f, 0.0113612f },
    { 0.0163916f, 0.0880132f, 0.8955950f },
};

// The game's picture is encoded for a 2.2 power, as Source's gamma table is (toneScale in shaderapi12.cpp).
constexpr float SdrGamma = 2.2f;
// Linear SDR level from which the scene's highlights are expanded: about 0.66 in the encoded picture, so midtones and
// skin stay at paper white and the sky, lights and reflections gain the display's headroom.
constexpr float Knee = 0.4f;
// How fast a pixel counts as interface with its difference from the scene: four 8-bit levels make it all interface.
constexpr float InterfaceGain = 255.0f / 4.0f;

constexpr float DefaultPaperWhite = 200.0f, MinPaperWhite = 80.0f, MaxPaperWhite = 1000.0f;
// A display that reports no peak luminance is taken as the lowest DisplayHDR tier.
constexpr float FallbackPeak = 400.0f;

// The brightest channel of a scene pixel (linear SDR, 1 is white) after expansion, relative to paper white. `ratio` is
// the display's peak over paper white; at 1 nothing is expanded.
inline float ExpandLevel(float level, float ratio)
{
    const float t = std::clamp((level - Knee) / (1.0f - Knee), 0.0f, 1.0f);
    return level + (ratio - 1.0f) * t * t;
}

struct ComposeConstants
{
    float paperWhite;                   // nits of SDR white for the interface and the unexpanded scene
    float peak;                         // nits the display shows at most
    float sceneCaptured;                // 1: the scene was copied before the interface was drawn; 0: all interface
};

// One pixel of the output pass, as the shader computes it: the canvas and the captured scene (encoded, 0 to 1; scene
// unused without a capture) to the three PQ-coded BT.2020 channels.
inline void ComposePixel(const float shown[3], const float drawn[3], const ComposeConstants& c, float out[3])
{
    float nits[3];
    for (int i = 0; i < 3; i++) nits[i] = std::pow(shown[i], SdrGamma) * c.paperWhite;
    if (c.sceneCaptured != 0.0f)
    {
        float scene[3], difference = 0.0f;
        for (int i = 0; i < 3; i++)
        {
            scene[i] = std::pow(drawn[i], SdrGamma);
            difference = (std::max)(difference, std::fabs(shown[i] - drawn[i]));
        }
        const float share = std::clamp(difference * InterfaceGain, 0.0f, 1.0f);
        const float level = (std::max)(scene[0], (std::max)(scene[1], scene[2]));
        const float gain = level > 0.0f ? ExpandLevel(level, (std::max)(c.peak / c.paperWhite, 1.0f)) / level : 1.0f;
        for (int i = 0; i < 3; i++) nits[i] = scene[i] * gain * c.paperWhite + (nits[i] - scene[i] * gain * c.paperWhite) * share;
    }
    for (int row = 0; row < 3; row++)
    {
        const float v = Bt709ToBt2020[row][0] * nits[0] + Bt709ToBt2020[row][1] * nits[1] + Bt709ToBt2020[row][2] * nits[2];
        out[row] = PqEncode((std::min)(v, c.peak));
    }
}

// What the output pass needs to know of a monitor.
struct Display
{
    bool hdr = false;                   // Windows has HDR on for it: its colour space is HDR10
    float minNits = 0.0f, peakNits = 0.0f, fullFrameNits = 0.0f;
    float primaries[4][2] = {};         // red, green, blue and the white point (CIE 1931 xy)
    float sdrWhiteNits = 0.0f;          // Windows' "SDR content brightness" for it; 0 when unknown

    bool operator==(const Display& o) const
    {
        return hdr == o.hdr && minNits == o.minNits && peakNits == o.peakNits && fullFrameNits == o.fullFrameNits && sdrWhiteNits == o.sdrWhiteNits &&
               memcmp(primaries, o.primaries, sizeof primaries) == 0;
    }
    bool operator!=(const Display& o) const { return !(*this == o); }
};

// The luminance a display reports is checked: some report none, or a full-frame level above the peak.
inline Display DescribeDisplay(const DXGI_OUTPUT_DESC1& d)
{
    Display out;
    out.hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    out.peakNits = std::isfinite(d.MaxLuminance) && d.MaxLuminance > 0.0f ? (std::min)(d.MaxLuminance, PqMaxNits) : FallbackPeak;
    out.minNits = std::isfinite(d.MinLuminance) ? std::clamp(d.MinLuminance, 0.0f, out.peakNits) : 0.0f;
    out.fullFrameNits = std::isfinite(d.MaxFullFrameLuminance) && d.MaxFullFrameLuminance > 0.0f ? (std::min)(d.MaxFullFrameLuminance, out.peakNits) : out.peakNits;
    const FLOAT* xy[4] = { d.RedPrimary, d.GreenPrimary, d.BluePrimary, d.WhitePoint };
    for (int i = 0; i < 4; i++) { out.primaries[i][0] = xy[i][0]; out.primaries[i][1] = xy[i][1]; }
    return out;
}
}  // namespace hdr
}  // namespace sa12
