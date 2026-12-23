// Occlusion culling of static props (docs/hiz-occlusion.md): the CPU half. The renderer (sa12/occluders.h) hands the game
// thread a capture of the main view's world depth as a grid of view distances; this header turns it into coarser levels and
// tests a prop's box against it. No D3D and no SDK: the shader API, its tests and the material system's studio services
// include it (C++17).
//
// Matrices are in the shader API's layout (row vectors, clip = point * view * projection), as sa12::Transforms keeps them.
#pragma once
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>

namespace occlusion
{
// What a texel holds for the sky and for anything at or beyond the far plane: no occluder.
constexpr float NoOccluder = FLT_MAX;

// One capture, as the renderer hands it over. `texels` holds width * height pairs (farthest, nearest view distance of the
// block of pixels the texel covers), row by row from the top; it stays valid until the next capture is taken.
struct Capture
{
    uint64_t frame = 0;                 // the game's frame number the capture was made in
    uint32_t sceneView = 0;             // which of that frame's scene views (the material system's count; 0 when not known)
    float view[16] = {}, projection[16] = {};
    int screenWidth = 0, screenHeight = 0;
    int width = 0, height = 0;          // texels
    int texelPixels = 0;                // a texel covers this many pixels each way (the last row and column may cover fewer)
    float depthStepScale = 0.0f;        // a distance w read back may be nearer than the surface by up to w * w * this
    float gpuMicroseconds = 0.0f;       // the capture pass on the GPU; 0 when the device has no timestamps
    const float* texels = nullptr;
};

// The world-space eye of a view matrix (sa12::Transforms::Camera).
inline void EyeOf(const float v[16], float eye[3])
{
    for (int i = 0; i < 3; i++) eye[i] = -(v[12] * v[i * 4] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]);
}

enum class Verdict
{
    Visible,        // tested: something in front of it is not nearer
    Hidden,         // tested: behind the capture's occluders wherever it lies on its screen
    NoCapture,      // none yet, or too old
    CameraMoved,    // the eye is not where the capture's was (also every view that is not the captured one)
    Edge,           // too close to the eye, or not wholly inside the capture's screen
    NearOccluder,   // the eye moved by rounding only, but an occluder is so near that even that could show past its edge
};

class Pyramid
{
public:
    // A capture older than this many game frames is not used: moving brush entities (doors) are in it.
    static constexpr uint64_t MaxAgeFrames = 5;
    // The eye must be where the capture's was. Turning and zooming change nothing (a ray from the same eye meets the same
    // surfaces), but a moved eye can see past an occluder's edge into what the capture never saw (a doorway behind a pole), so
    // nothing is culled then. Equal up to the rounding of the eye taken back out of a turned view matrix: this share of the
    // eye's largest coordinate, and never less than StillEyeFloor units.
    static constexpr float StillEyeRelative = 1.0f / 262144.0f;
    static constexpr float StillEyeFloor = 1.0f / 1024.0f;
    // Within that rounding, an occluder's edge could let through a sliver this wide (pixels) at most; nearer occluders are not trusted.
    static constexpr float MaxRevealPixels = 1.0f / 16.0f;
    // A corner nearer to the eye plane than this (units) leaves the test: the projection is unreliable there.
    static constexpr float MinCornerDistance = 1.0f;
    // The occluder's distance is raised by this share before it is compared: rounding of the depth and of its conversion.
    static constexpr float RelativeSlack = 1e-3f;
    // Widened by one pixel: the temporal methods' sub-pixel jitter and rasterisation's rounding of the edges.
    static constexpr float EdgePixels = 1.0f;
    // A rectangle is read at the finest level where it spans at most this many texels each way.
    static constexpr int MaxSpan = 4;

    bool Valid() const { return capture.texels != nullptr; }
    const Capture& Current() const { return capture; }

    // Takes a new capture (its texels must stay valid while it is the current one) and builds the coarser levels.
    void Adopt(const Capture& c)
    {
        capture = c;
        for (int r = 0; r < 4; r++)
            for (int k = 0; k < 4; k++)
                viewProjection[r * 4 + k] = c.view[r * 4] * c.projection[k] + c.view[r * 4 + 1] * c.projection[4 + k] +
                                            c.view[r * 4 + 2] * c.projection[8 + k] + c.view[r * 4 + 3] * c.projection[12 + k];
        EyeOf(c.view, eye);
        const float xScale = std::fabs(c.projection[0]), yScale = std::fabs(c.projection[5]);
        const float tanX = xScale > 0 ? 1.0f / xScale : 0.0f, tanY = yScale > 0 ? 1.0f / yScale : 0.0f;
        const float k = std::sqrt(1.0f + tanX * tanX + tanY * tanY);
        // A point at view distance d seen from an eye moved by e turns by at most e / d * k (k: the corner ray's length over its
        // distance), which moves it on the screen by at most that times focal * (1 + k) pixels.
        const float focal = (std::max)(0.5f * float(c.screenWidth) * xScale, 0.5f * float(c.screenHeight) * yScale);
        shiftScale = focal * k * (1.0f + k);
        BuildLevels();
    }

    // How far (units) an eye at `at` may be from the capture's and still count as the same: the rounding of its coordinates.
    static float StillEyeLimit(const float at[3])
    {
        const float largest = (std::max)({ std::fabs(at[0]), std::fabs(at[1]), std::fabs(at[2]) });
        return (std::max)(StillEyeFloor, largest * StillEyeRelative);
    }

    // Whether the box (model space, `modelToWorld` a Source matrix3x4_t: world = M * point) is hidden from the eye at `eyeNow`
    // in game frame `frame`.
    Verdict Test(const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], const float eyeNow[3], uint64_t frame) const
    {
        if (!Valid() || frame < capture.frame || frame - capture.frame > MaxAgeFrames) return Verdict::NoCapture;
        const float dx = eyeNow[0] - eye[0], dy = eyeNow[1] - eye[1], dz = eyeNow[2] - eye[2];
        const float eyeShift = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(eyeShift <= StillEyeLimit(eye))) return Verdict::CameraMoved;

        Rect rect;
        float propNear = 0.0f;
        if (!Project(boxMin, boxMax, modelToWorld, rect, propNear)) return Verdict::Edge;
        const Span span = Read(rect);
        if (!Behind(span, propNear)) return Verdict::Visible;
        // Rounding moved the eye: a ray to the prop now can pass an occluder's edge by at most shiftScale * shift / distance pixels.
        if (eyeShift > 0.0f && !(span.nearest * MaxRevealPixels >= shiftScale * eyeShift)) return Verdict::NearOccluder;
        return Verdict::Hidden;
    }

private:
    struct Rect { float x0, y0, x1, y1; };      // pixels of the capture's screen, y down; x1 and y1 exclusive
    struct Span { float farthest, nearest; };

    Capture capture;
    float viewProjection[16] = {};
    float eye[3] = {};
    float shiftScale = 0.0f;                    // pixels of shift per unit of eye movement, times the occluder's distance
    std::vector<std::vector<float>> levels;     // level 1 up; level 0 is the capture's own texels
    std::vector<int> widths, heights;           // every level's, from 0

    const float* Level(size_t l) const { return l == 0 ? capture.texels : levels[l - 1].data(); }

    // Each texel of a level: the farthest and nearest of the 2x2 texels below it (1x2 or 2x1 at an odd last column or row).
    void BuildLevels()
    {
        widths.assign(1, capture.width);
        heights.assign(1, capture.height);
        size_t used = 0;
        while (widths.back() > 1 || heights.back() > 1)
        {
            const int w = widths.back(), h = heights.back();
            const int nw = (w + 1) / 2, nh = (h + 1) / 2;
            if (levels.size() <= used) levels.emplace_back();
            std::vector<float>& next = levels[used];
            next.resize(size_t(nw) * nh * 2);
            const float* below = Level(widths.size() - 1);
            for (int y = 0; y < nh; y++)
                for (int x = 0; x < nw; x++)
                {
                    float farthest = 0.0f, nearest = NoOccluder;
                    for (int sy = 2 * y; sy < (std::min)(2 * y + 2, h); sy++)
                        for (int sx = 2 * x; sx < (std::min)(2 * x + 2, w); sx++)
                        {
                            const float* t = below + (size_t(sy) * w + sx) * 2;
                            farthest = (std::max)(farthest, t[0]);
                            nearest = (std::min)(nearest, t[1]);
                        }
                    next[(size_t(y) * nw + x) * 2] = farthest;
                    next[(size_t(y) * nw + x) * 2 + 1] = nearest;
                }
            widths.push_back(nw);
            heights.push_back(nh);
            used++;
        }
    }

    // The box's rectangle on the capture's screen and its nearest view distance; false when a corner is at the eye plane or the
    // rectangle is not wholly on the screen. The 8 corners are the centre's clip position plus or minus the three half-axes'.
    bool Project(const float boxMin[3], const float boxMax[3], const float m[3][4], Rect& rect, float& nearest) const
    {
        const float* vp = viewProjection;
        constexpr int Out[3] = { 0, 1, 3 };          // clip x, y and w
        float centre[3], axis[3][3];
        float world[3];
        for (int r = 0; r < 3; r++)
            world[r] = m[r][0] * 0.5f * (boxMin[0] + boxMax[0]) + m[r][1] * 0.5f * (boxMin[1] + boxMax[1]) + m[r][2] * 0.5f * (boxMin[2] + boxMax[2]) + m[r][3];
        for (int j = 0; j < 3; j++) centre[j] = world[0] * vp[Out[j]] + world[1] * vp[4 + Out[j]] + world[2] * vp[8 + Out[j]] + vp[12 + Out[j]];
        for (int a = 0; a < 3; a++)
        {
            const float half = 0.5f * (boxMax[a] - boxMin[a]);
            const float v[3] = { m[0][a] * half, m[1][a] * half, m[2][a] * half };
            for (int j = 0; j < 3; j++) axis[a][j] = v[0] * vp[Out[j]] + v[1] * vp[4 + Out[j]] + v[2] * vp[8 + Out[j]];
        }
        float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
        nearest = FLT_MAX;
        for (int corner = 0; corner < 8; corner++)
        {
            float c[3];
            for (int j = 0; j < 3; j++)
                c[j] = centre[j] + (corner & 1 ? axis[0][j] : -axis[0][j]) + (corner & 2 ? axis[1][j] : -axis[1][j]) + (corner & 4 ? axis[2][j] : -axis[2][j]);
            if (!(c[2] >= MinCornerDistance)) return false;
            const float x = c[0] / c[2], y = c[1] / c[2];
            x0 = (std::min)(x0, x); x1 = (std::max)(x1, x);
            y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
            nearest = (std::min)(nearest, c[2]);
        }
        const float w = float(capture.screenWidth), h = float(capture.screenHeight);
        rect = { (x0 * 0.5f + 0.5f) * w - EdgePixels, (0.5f - y1 * 0.5f) * h - EdgePixels, (x1 * 0.5f + 0.5f) * w + EdgePixels, (0.5f - y0 * 0.5f) * h + EdgePixels };
        return Inside(rect);
    }

    // Every occluder of the span lies in front of `propNear`, with the slack for rounding.
    bool Behind(const Span& s, float propNear) const
    {
        if (s.farthest >= NoOccluder) return false;
        return s.farthest * (1.0f + RelativeSlack) + capture.depthStepScale * s.farthest * s.farthest < propNear;
    }

    bool Inside(const Rect& r) const { return r.x0 >= 0.0f && r.y0 >= 0.0f && r.x1 <= float(capture.screenWidth) && r.y1 <= float(capture.screenHeight); }

    // The farthest and nearest distance over every texel the rectangle touches, at the finest level where it spans at most
    // MaxSpan texels each way. The rectangle is inside the screen.
    Span Read(const Rect& r) const
    {
        const float t = float(capture.texelPixels);
        int x0 = int(r.x0 / t), y0 = int(r.y0 / t);
        int x1 = (std::max)(x0, int(std::ceil(r.x1 / t)) - 1), y1 = (std::max)(y0, int(std::ceil(r.y1 / t)) - 1);
        size_t level = 0;
        while (level + 1 < widths.size() && (x1 - x0 >= MaxSpan || y1 - y0 >= MaxSpan))
        {
            x0 >>= 1; y0 >>= 1; x1 >>= 1; y1 >>= 1;
            level++;
        }
        const int w = widths[level];
        x1 = (std::min)(x1, w - 1); y1 = (std::min)(y1, heights[level] - 1);
        const float* texels = Level(level);
        Span s{ 0.0f, NoOccluder };
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++)
            {
                const float* texel = texels + (size_t(y) * w + x) * 2;
                s.farthest = (std::max)(s.farthest, texel[0]);
                s.nearest = (std::min)(s.nearest, texel[1]);
            }
        return s;
    }
};
}  // namespace occlusion
