#include "eyes.h"

#include "vec_math.h"

#include <algorithm>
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

// The vector through the inverse of the matrix's rotation (0x180065A10).
Vec3 rotateBackLikeStock(const Vec3& v, const BoneMatrix& m) {
    return {(m.m[1][0] * v.y + v.x * m.m[0][0]) + m.m[2][0] * v.z,
            (m.m[0][1] * v.x + m.m[1][1] * v.y) + m.m[2][1] * v.z,
            (m.m[0][2] * v.x + m.m[1][2] * v.y) + m.m[2][2] * v.z};
}

// The angle of a lid: the arc sine of the height each flex reaches (in radii of the eyeball) times the flex's weight, summed in double
// precision and rounded to float after each term.
float lidAngle(const int32_t (&flexDescs)[3], const float (&heights)[3], float inverseRadius, std::span<const float> weights) {
    float angle = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float weight = static_cast<uint32_t>(flexDescs[i]) < weights.size() ? weights[static_cast<size_t>(flexDescs[i])] : 0.0f;
        const float height = std::clamp(inverseRadius * heights[i], -1.0f, 1.0f);
        angle = static_cast<float>(static_cast<double>(angle) + std::asin(static_cast<double>(height)) * static_cast<double>(weight));
    }
    return angle;
}

// The height along the eyeball's up vector of the point `angle` above the direction the eye looks in, both in the bone's space.
float lidHeight(float angle, const MdlEyeball& eyeball, const Vec3& forward, const Vec3& up) {
    const float along = std::cos(angle) * eyeball.radius;
    const float above = std::sin(angle) * eyeball.radius;
    return ((forward.y * along + up.y * above) * eyeball.up.y + (forward.x * along + up.x * above) * eyeball.up.x) +
           (forward.z * along + up.z * above) * eyeball.up.z;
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

EyeVars computeEyeVars(const MdlEyeball& eyeball, const BoneMatrix& bone, const ViewState& view, const StudioRenderConfig& config) {
    const EyeFrame frame = computeEyeFrame(eyeball, bone, view.eyeTarget, config);
    EyeVars vars{};
    const Vec3 origin = transformPointLikeStock(eyeball.org, bone);
    std::copy_n(&origin.x, 3, vars.origin);
    std::copy_n(&eyeball.up.x, 3, vars.up);
    storePlane(frame.right, frame.scale, frame.origin, vars.irisU);
    storePlane(frame.up, frame.scale, frame.origin, vars.irisV);
    const float glintScale = 0.5f / eyeball.radius;
    const auto glintPlane = [&](const Vec3& axis, float out[4]) {
        out[0] = glintScale * axis.x;
        out[1] = glintScale * axis.y;
        out[2] = glintScale * axis.z;
        out[3] = 0.5f - ((frame.origin.y * out[1] + frame.origin.x * out[0]) + frame.origin.z * out[2]);
    };
    glintPlane(view.right, vars.glintU);
    glintPlane(view.up, vars.glintV);
    return vars;
}

void applyEyelidWeights(const MdlEyeball& eyeball, const BoneMatrix& bone, const EyeFrame& frame, std::span<float> weights) {
    if (eyeball.nonFacs || eyeball.radius == 0.0f) return;
    const float inverseRadius = 1.0f / eyeball.radius;
    const float upper = lidAngle(eyeball.upperFlexDesc, eyeball.upperTarget, inverseRadius, weights);
    const float lower = lidAngle(eyeball.lowerFlexDesc, eyeball.lowerTarget, inverseRadius, weights);
    const Vec3 forward = rotateBackLikeStock(frame.forward, bone);
    const Vec3 up = rotateBackLikeStock(frame.up, bone);
    if (static_cast<uint32_t>(eyeball.upperLidFlexDesc) < weights.size()) weights[static_cast<size_t>(eyeball.upperLidFlexDesc)] = lidHeight(upper, eyeball, forward, up);
    if (static_cast<uint32_t>(eyeball.lowerLidFlexDesc) < weights.size()) weights[static_cast<size_t>(eyeball.lowerLidFlexDesc)] = lidHeight(lower, eyeball, forward, up);
}

}   // namespace sr
