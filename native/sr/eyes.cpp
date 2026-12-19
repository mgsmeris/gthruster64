#include "eyes.h"

#include "vec_math.h"

#include <cmath>

namespace sr {

namespace {

constexpr uint32_t kConfigEyeMove = 1u << 0;           // StudioRenderConfig::bEyeMove: the eyes follow the view target
constexpr float kInverseSqrtThree = 0.5773672f;        // the constant stock scales the bone matrix's scale with

// The point through the matrix (stock 0x180065B10) and the vector through its rotation (0x180065A90); the sums are in the order compiled.
Vec3 transformPointLikeStock(const Vec3& p, const BoneMatrix& m) {
    return {(m.m[0][1] * p.y + p.x * m.m[0][0]) + (m.m[0][2] * p.z + m.m[0][3]),
            (m.m[1][1] * p.y + m.m[1][0] * p.x) + (m.m[1][2] * p.z + m.m[1][3]),
            (m.m[2][1] * p.y + m.m[2][0] * p.x) + (m.m[2][2] * p.z + m.m[2][3])};
}

Vec3 rotateLikeStock(const Vec3& v, const BoneMatrix& m) {
    return {(m.m[0][1] * v.y + v.x * m.m[0][0]) + m.m[0][2] * v.z,
            (m.m[1][1] * v.y + m.m[1][0] * v.x) + m.m[1][2] * v.z,
            (m.m[2][1] * v.y + m.m[2][0] * v.x) + m.m[2][2] * v.z};
}

Vec3 normalizedLikeStock(Vec3 v) {
    float components[3] = {v.x, v.y, v.z};
    normalizeLikeStock(components);
    return {components[0], components[1], components[2]};
}

// A coordinate moved away from zero by `shift`: the sign is -1, 0 or 1 as the coordinate is negative, zero or positive.
float shifted(float coordinate, float shift) {
    const float sign = coordinate < 0.0f ? -1.0f : (0.0f < coordinate ? 1.0f : 0.0f);
    return sign * shift + coordinate;
}

// The lengths of the matrix's three columns, and the length of that vector (0x1800660F0).
float matrixScale(const BoneMatrix& m) {
    const float x = std::sqrt((m.m[1][0] * m.m[1][0] + m.m[0][0] * m.m[0][0]) + m.m[2][0] * m.m[2][0]);
    const float y = std::sqrt((m.m[1][1] * m.m[1][1] + m.m[0][1] * m.m[0][1]) + m.m[2][1] * m.m[2][1]);
    const float z = std::sqrt((m.m[1][2] * m.m[1][2] + m.m[0][2] * m.m[0][2]) + m.m[2][2] * m.m[2][2]);
    return std::sqrt((x * x + y * y) + z * z);
}

// The plane (normal times -scale, offset so the origin maps to the texture's centre) the shader dots a point with.
void storePlane(const Vec3& axis, float scale, const Vec3& origin, float out[4]) {
    out[0] = -scale * axis.x;
    out[1] = -scale * axis.y;
    out[2] = -scale * axis.z;
    out[3] = 0.5f - ((origin.y * out[1] + origin.x * out[0]) + origin.z * out[2]);
}

}   // namespace

EyeFrame computeEyeFrame(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config) {
    const Vec3 shiftedOrigin = {shifted(eyeball.org.x, config.eyeShiftX), shifted(eyeball.org.y, config.eyeShiftY), shifted(eyeball.org.z, config.eyeShiftZ)};
    const Vec3 origin = transformPointLikeStock(shiftedOrigin, bone);
    const Vec3 boneUp = rotateLikeStock(eyeball.up, bone);

    Vec3 forward = normalizedLikeStock({target.x - origin.x, target.y - origin.y, target.z - origin.z});
    if (!(config.flags & kConfigEyeMove)) {
        const Vec3 own = rotateLikeStock(eyeball.forward, bone);
        forward = {-own.x, -own.y, -own.z};
    }

    Vec3 right = normalizedLikeStock({forward.y * boneUp.z - forward.z * boneUp.y, forward.z * boneUp.x - forward.x * boneUp.z, forward.x * boneUp.y - forward.y * boneUp.x});
    const float sideways = eyeball.zOffset + eyeball.zOffset;
    forward = normalizedLikeStock({sideways * right.x + forward.x, sideways * right.y + forward.y, sideways * right.z + forward.z});
    right = normalizedLikeStock({forward.y * boneUp.z - boneUp.y * forward.z, forward.z * boneUp.x - forward.x * boneUp.z, boneUp.y * forward.x - forward.y * boneUp.x});
    const Vec3 up = normalizedLikeStock({forward.z * right.y - forward.y * right.z, forward.x * right.z - right.x * forward.z, right.x * forward.y - forward.x * right.y});

    // The reciprocal and the sum are in double precision in stock (the constant is a double), rounded once.
    float scale = static_cast<float>(1.0 / static_cast<double>(eyeball.irisScale) + static_cast<double>(config.eyeSize));
    const float boneScale = matrixScale(bone) * kInverseSqrtThree;
    if (0.0f < boneScale) scale = scale * boneScale;
    if (0.0f < scale) scale = 1.0f / scale;

    return {origin, forward, right, up, scale};
}

EyeShaderParams computeEyeParams(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config) {
    const EyeFrame frame = computeEyeFrame(eyeball, bone, target, config);
    EyeShaderParams params{};
    params.origin[0] = frame.origin.x;
    params.origin[1] = frame.origin.y;
    params.origin[2] = frame.origin.z;
    storePlane(frame.right, frame.scale, frame.origin, params.irisU);
    storePlane(frame.up, frame.scale, frame.origin, params.irisV);
    return params;
}

}   // namespace sr
