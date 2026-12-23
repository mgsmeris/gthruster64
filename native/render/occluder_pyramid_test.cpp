// Offline test of the occlusion test of static props (render/occluder_pyramid.h) on synthetic captures: a 1024x1024 screen,
// 90 degrees each way, the eye at the origin looking along +z, a wall at distance 100 over the middle half of the screen, sky
// over the top eighth and far ground everywhere else. Prints one line per case; exits 1 on the first verdict that differs from the expected one.
#include "occluder_pyramid.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using occlusion::Verdict;

constexpr int kScreen = 1024;
constexpr int kTexelPixels = 8;
constexpr int kTexels = kScreen / kTexelPixels;
constexpr float kWallDistance = 100.0f;
constexpr float kGroundDistance = 10000.0f;
constexpr int kWallLow = kScreen / 4, kWallHigh = 3 * kScreen / 4;     // pixels, both axes
constexpr int kSkyHigh = kScreen / 8;                                   // pixel rows above this are sky
constexpr uint64_t kCaptureFrame = 100;
constexpr float kNear = 4.0f, kFar = 20000.0f;

const char* NameOf(Verdict v)
{
    switch (v)
    {
    case Verdict::Visible: return "visible";
    case Verdict::Hidden: return "hidden";
    case Verdict::NoCapture: return "no capture";
    case Verdict::CameraMoved: return "camera moved";
    case Verdict::Edge: return "edge";
    case Verdict::NearOccluder: return "near occluder";
    }
    return "?";
}

// Texels of a capture: `occluder(px, py)` is the distance at the centre pixel of each texel; farthest and nearest are equal.
template <typename Occluder>
std::vector<float> MakeTexels(Occluder occluder)
{
    std::vector<float> texels(size_t(kTexels) * kTexels * 2);
    for (int y = 0; y < kTexels; y++)
        for (int x = 0; x < kTexels; x++)
        {
            const float d = occluder(x * kTexelPixels + kTexelPixels / 2, y * kTexelPixels + kTexelPixels / 2);
            texels[(size_t(y) * kTexels + x) * 2] = d;
            texels[(size_t(y) * kTexels + x) * 2 + 1] = d;
        }
    return texels;
}

occlusion::Capture MakeCapture(const std::vector<float>& texels)
{
    occlusion::Capture c;
    c.frame = kCaptureFrame;
    for (int i = 0; i < 4; i++) c.view[i * 5] = 1.0f;          // identity: the eye at the origin, view space = world space
    c.projection[0] = 1.0f;                                     // D3D perspective, row vectors, 90 degrees each way
    c.projection[5] = 1.0f;
    c.projection[10] = kFar / (kFar - kNear);
    c.projection[11] = 1.0f;
    c.projection[14] = -kNear * kFar / (kFar - kNear);
    c.screenWidth = c.screenHeight = kScreen;
    c.width = c.height = kTexels;
    c.texelPixels = kTexelPixels;
    c.texels = texels.data();
    return c;
}

int g_failures = 0;

// A box of half-size `half` about `centre`, optionally turned 90 degrees about z, tested from `eye` in `frame`.
void Expect(const occlusion::Pyramid& pyramid, const char* name, const float centre[3], float half, Verdict expected,
            const float eye[3] = nullptr, uint64_t frame = kCaptureFrame, bool turned = false)
{
    const float boxMin[3] = { -half, -half, -half }, boxMax[3] = { half, half, half };
    float m[3][4] = { { 1, 0, 0, centre[0] }, { 0, 1, 0, centre[1] }, { 0, 0, 1, centre[2] } };
    if (turned)
    {
        m[0][0] = 0; m[0][1] = -1;
        m[1][0] = 1; m[1][1] = 0;
    }
    const float origin[3] = {};
    const Verdict got = pyramid.Test(boxMin, boxMax, m, eye ? eye : origin, frame);
    const bool ok = got == expected;
    std::printf("%s %-44s %s (expected %s)\n", ok ? "ok  " : "FAIL", name, NameOf(got), NameOf(expected));
    if (!ok) g_failures++;
}

}  // namespace

int main()
{
    const std::vector<float> wallTexels = MakeTexels([](int px, int py) {
        const bool wall = px >= kWallLow && px < kWallHigh && py >= kWallLow && py < kWallHigh;
        if (wall) return kWallDistance;
        return py < kSkyHigh ? occlusion::NoOccluder : kGroundDistance;
    });
    occlusion::Pyramid pyramid;
    pyramid.Adopt(MakeCapture(wallTexels));

    const float behind[3] = { 0, 0, 500 }, beside[3] = { 400, 0, 500 }, above[3] = { 0, 400, 500 };
    const float straddling[3] = { 250, 0, 500 }, inFront[3] = { 0, 0, 50 }, nearWallEdge[3] = { 150, 0, 500 };
    const float atEye[3] = { 0, 0, 0.5f }, offScreen[3] = { 2000, 0, 500 }, inFrontOfGround[3] = { 0, 3000, 5000 };
    const float beyondGround[3] = { 0, 7200, 12000 }, inSkyBeyondGround[3] = { 0, 13500, 15000 };

    Expect(pyramid, "behind the wall", behind, 20, Verdict::Hidden);
    Expect(pyramid, "behind the wall, turned about z", behind, 20, Verdict::Hidden, nullptr, kCaptureFrame, true);
    Expect(pyramid, "large box behind the wall (coarse level)", behind, 150, Verdict::Hidden);
    Expect(pyramid, "beside the wall", beside, 20, Verdict::Visible);
    Expect(pyramid, "above the wall", above, 20, Verdict::Visible);
    Expect(pyramid, "partly behind the wall", straddling, 20, Verdict::Visible);
    Expect(pyramid, "in front of the wall", inFront, 10, Verdict::Visible);
    Expect(pyramid, "in front of the far ground", inFrontOfGround, 20, Verdict::Visible);
    Expect(pyramid, "beyond the far ground", beyondGround, 20, Verdict::Hidden);
    Expect(pyramid, "in the sky, beyond the ground's distance", inSkyBeyondGround, 200, Verdict::Visible);
    Expect(pyramid, "corner at the eye plane", atEye, 1, Verdict::Edge);
    Expect(pyramid, "off the screen", offScreen, 20, Verdict::Edge);

    // Frames: up to MaxAgeFrames old is used; older, or a capture from the future, is not.
    Expect(pyramid, "capture MaxAgeFrames old", behind, 20, Verdict::Hidden, nullptr, kCaptureFrame + occlusion::Pyramid::MaxAgeFrames);
    Expect(pyramid, "capture MaxAgeFrames + 1 old", behind, 20, Verdict::NoCapture, nullptr, kCaptureFrame + occlusion::Pyramid::MaxAgeFrames + 1);
    Expect(pyramid, "capture newer than the frame", behind, 20, Verdict::NoCapture, nullptr, kCaptureFrame - 1);

    // Eye movement. Only rounding of the eye is allowed; with it a sliver past an occluder's edge stays under MaxRevealPixels,
    // and an occluder too near for that is not trusted.
    const float moved5[3] = { 5, 0, 0 }, movedSideways[3] = { 0, 5, 3 };
    const float rounded[3] = { 1.0f / 2048.0f, 0, 0 };
    Expect(pyramid, "near the wall's edge, eye still", nearWallEdge, 20, Verdict::Hidden);
    Expect(pyramid, "behind the wall, eye moved by rounding", behind, 20, Verdict::Hidden, rounded);
    Expect(pyramid, "behind the wall, eye moved 5", behind, 20, Verdict::CameraMoved, moved5);
    Expect(pyramid, "behind the wall, eye moved 5 up and forward", behind, 20, Verdict::CameraMoved, movedSideways);

    const std::vector<float> closeTexels = MakeTexels([](int, int) { return 4.0f; });
    occlusion::Pyramid close;
    close.Adopt(MakeCapture(closeTexels));
    Expect(close, "everything behind an occluder at 4, eye still", behind, 20, Verdict::Hidden);
    Expect(close, "behind an occluder at 4, eye moved by rounding", behind, 20, Verdict::NearOccluder, rounded);

    // A pole at 100 in front of a doorway in a wall at 500; the doorway lies wholly behind the pole, so the capture never saw it.
    // A prop at 600 behind both is hidden from the capture's eye, but 10 units to the side the ray to it passes the pole (at x
    // 8.3 where the pole ends at 5) and goes through the doorway (x 1.7 of 15): it must not be culled.
    const std::vector<float> poleTexels = MakeTexels([](int px, int) {
        constexpr float kPoleHalf = 5.0f, kPoleDistance = 100.0f, kDoorwayWallDistance = 500.0f;
        const float x = (float(px) + 0.5f) / kScreen * 2.0f - 1.0f;     // the view ray's x over z
        return std::fabs(x) * kPoleDistance <= kPoleHalf ? kPoleDistance : kDoorwayWallDistance;
    });
    occlusion::Pyramid pole;
    pole.Adopt(MakeCapture(poleTexels));
    const float behindPole[3] = { 0, 0, 600 }, movedBesidePole[3] = { 10, 0, 0 };
    Expect(pole, "behind a pole before a doorway, eye still", behindPole, 2, Verdict::Hidden);
    Expect(pole, "behind a pole before a doorway, eye moved 10", behindPole, 2, Verdict::CameraMoved, movedBesidePole);

    // No capture adopted.
    const occlusion::Pyramid empty;
    Expect(empty, "no capture yet", behind, 20, Verdict::NoCapture);

    std::printf(g_failures ? "occluder pyramid test: %d FAILED\n" : "occluder pyramid test: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
