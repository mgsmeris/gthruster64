// The eye job (docs/studiorender-rewrite.md 3.5): what stock does per eyeball before it draws the eye mesh, as the values the
// eye shader reads. The eye geometry itself is an ordinary group of the model (HwGroup::eyeball), skinned like the rest, so
// the job only computes the iris projection: the eye's world position and the two planes that map a point to the iris
// texture's coordinates (`$eyeorigin`, `$irisu`, `$irisv`).
//
// Structure read from studiorender.dll 0x1800251AD-0x180025546 (eye basis from the target direction and the bone's up vector,
// right = forward x up, up = right x forward, planes scaled by the iris size, offset by 0.5 minus the origin's projection).
// The scale and eye-shift terms were not traced to their sources: the scale is 1 / (2 radius irisScale eyeSize) as the SDK
// documents it, and the configuration's eye shift is not applied.
#pragma once
#include "a2_api.h"
#include "gmod/studio_gmod.h"

namespace sr {

// `bone` is the eyeball's bone to world matrix; `target` is the point the eyes look at (SetEyeViewTarget).
EyeShaderParams computeEyeParams(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config);

}   // namespace sr
