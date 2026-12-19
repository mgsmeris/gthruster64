// The size in pixels of a sphere on screen, as the stock render context computes it (materialsystem.dll 0x180035190 for the diameter and
// 0x180019220 for the width): two points a radius above and below the centre along the view's up vector go through the view and
// projection matrices, and the distance of their clip space heights is scaled by half the viewport height. A point behind the near
// limit of 0.001 keeps its height multiplied by 1000 instead of divided by w.
#pragma once
#include <cmath>

#include "mathlib/vector.h"
#include "mathlib/vmatrix.h"

namespace g64ms {

inline float pixelDiameterOfSphere(const ::VMatrix& view, const ::VMatrix& projection, int viewportHeight, const Vector& origin, float radius) {
    constexpr float kNearW = 0.001f;
    constexpr float kBehindScale = 1000.0f;
    // The clip space height and w of a point: the row of the projection that gives y and the one that gives w, applied to the view space point.
    const auto clip = [&](const float point[3]) {
        float eye[4];
        for (int row = 0; row < 4; ++row) eye[row] = view.m[row][0] * point[0] + view.m[row][1] * point[1] + view.m[row][2] * point[2] + view.m[row][3];
        float y = 0.0f, w = 0.0f;
        for (int column = 0; column < 4; ++column) {
            y += projection.m[1][column] * eye[column];
            w += projection.m[3][column] * eye[column];
        }
        return w >= kNearW ? y / w : y * kBehindScale;
    };
    const float above[3] = {origin.x + view.m[1][0] * radius, origin.y + view.m[1][1] * radius, origin.z + view.m[1][2] * radius};
    const float below[3] = {origin.x - view.m[1][0] * radius, origin.y - view.m[1][1] * radius, origin.z - view.m[1][2] * radius};
    return static_cast<float>(static_cast<double>(std::fabs(clip(below) - clip(above))) * viewportHeight * 0.5);
}

// The stock width is twice the diameter (0x180019220 multiplies the slot 84 result by 2).
inline float pixelWidthOfSphere(const ::VMatrix& view, const ::VMatrix& projection, int viewportHeight, const Vector& origin, float radius) {
    return pixelDiameterOfSphere(view, projection, viewportHeight, origin, radius) * 2.0f;
}

}   // namespace g64ms
