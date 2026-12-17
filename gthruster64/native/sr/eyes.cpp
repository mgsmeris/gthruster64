#include "eyes.h"

#include "vec_math.h"

#include <cmath>

namespace sr {

namespace {

constexpr uint32_t kConfigEyeMove = 1u << 0;           // StudioRenderConfig::bEyeMove: the eyes follow the view target
constexpr float kMinimumScale = 1e-6f;

void store(const Vec3& plane, float offset, float out[4]) {
    out[0] = plane.x;
    out[1] = plane.y;
    out[2] = plane.z;
    out[3] = offset;
}

}   // namespace

EyeShaderParams computeEyeParams(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config) {
    const Vec3 origin = transformPoint(bone, eyeball.org);
    const Vec3 boneUp = rotateVector(bone, eyeball.up);
    const Vec3 forward = (config.flags & kConfigEyeMove) ? normalized((target - origin)) : normalized(rotateVector(bone, eyeball.forward));
    const Vec3 right = normalized(cross(forward, boneUp));
    const Vec3 up = normalized(cross(right, forward));

    float irisSize = 2.0f * eyeball.radius * eyeball.irisScale * config.eyeSize;
    if (std::abs(irisSize) < kMinimumScale) irisSize = kMinimumScale;
    const float scale = 1.0f / irisSize;

    const Vec3 irisU = (right * scale);
    const Vec3 irisV = (up * -scale);
    EyeShaderParams params{};
    params.origin[0] = origin.x;
    params.origin[1] = origin.y;
    params.origin[2] = origin.z;
    store(irisU, 0.5f - dot(origin, irisU), params.irisU);
    store(irisV, 0.5f - dot(origin, irisV), params.irisV);
    return params;
}

}   // namespace sr
