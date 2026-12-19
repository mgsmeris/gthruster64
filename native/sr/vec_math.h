// The small vector operations the job-side code (decals, eyes, debug lines) shares. Plain float arithmetic on Vec3 and the
// 3x4 bone matrices.
#pragma once
#include "a2_api.h"

#include <cmath>

namespace sr {

inline Vec3 operator+(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(const Vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(const Vec3& a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalized(const Vec3& a) {
    const float l = length(a);
    return l > 0.0f ? a * (1.0f / l) : a;
}

// The studio code's vector normalisation (stock 0x180065470): scales by 1 / (length + epsilon) in place and returns the length.
// A zero vector stays zero and a unit vector comes out a few ulps short of unit, as in stock.
inline float normalizeLikeStock(float v[3]) {
    constexpr float kEpsilon = 1.1920929e-07f;
    const float length = std::sqrt((v[0] * v[0] + v[1] * v[1]) + v[2] * v[2]);
    const float scale = 1.0f / (length + kEpsilon);
    v[0] *= scale;
    v[1] *= scale;
    v[2] *= scale;
    return length;
}

inline Vec3 transformPoint(const BoneMatrix& m, const Vec3& p) {
    return {m.m[0][0] * p.x + m.m[0][1] * p.y + m.m[0][2] * p.z + m.m[0][3],
            m.m[1][0] * p.x + m.m[1][1] * p.y + m.m[1][2] * p.z + m.m[1][3],
            m.m[2][0] * p.x + m.m[2][1] * p.y + m.m[2][2] * p.z + m.m[2][3]};
}

inline Vec3 rotateVector(const BoneMatrix& m, const Vec3& v) {
    return {m.m[0][0] * v.x + m.m[0][1] * v.y + m.m[0][2] * v.z,
            m.m[1][0] * v.x + m.m[1][1] * v.y + m.m[1][2] * v.z,
            m.m[2][0] * v.x + m.m[2][1] * v.y + m.m[2][2] * v.z};
}

}   // namespace sr
