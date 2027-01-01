// The eye job (docs/studiorender-rewrite.md 3.5): what stock does per eyeball before it draws the eye mesh, as the values the
// eye shader reads. The eye geometry itself is an ordinary group of the model (HwGroup::eyeball), skinned like the rest, so
// the job only computes the iris projection: the eye's world position and the two planes that map a point to the iris
// texture's coordinates (`$eyeorigin`, `$irisu`, `$irisv`).
//
// A transliteration of stock studiorender.dll 0x1800250A0 (the floating point order included; fronttest calls the stock
// function and compares every bit): the eyeball's origin moved by the configuration's eye shift in the direction of the
// origin's own sign, the view direction (to the view target, or the eyeball's own forward vector negated when the eye does not
// follow), a basis from it and the bone's up vector, the eyeball's z offset applied sideways, and a scale from the iris scale,
// the configured eye size and the bone matrix's own scale.
#pragma once
#include "a2_api.h"
#include "context_block.h"
#include "gmod/studio_gmod.h"

#include <span>

namespace sr {

// What stock keeps in the eye record besides the shader values: the world position of the eye (record +0x38) and the unit
// vectors of its basis (+0x44 forward, +0x50 right, +0x5C up), with the iris plane scale. The glint uses the first two.
struct EyeFrame {
    Vec3 origin, forward, right, up;
    float scale;
};

EyeFrame computeEyeFrame(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config);

// `bone` is the eyeball's bone to world matrix; `target` is the point the eyes look at (SetEyeViewTarget).
EyeShaderParams computeEyeParams(const MdlEyeball& eyeball, const BoneMatrix& bone, const Vec3& target, const StudioRenderConfig& config);

// What stock writes into the eye material (0xFFC0): the origin without the configured shift, the eyeball's own up vector, and the planes of
// the glint, which faces the viewer (0x24A60).
// `frame` is the eye's, for the same bone.
EyeVars computeEyeVars(const MdlEyeball& eyeball, const BoneMatrix& bone, const EyeFrame& frame, const ViewState& view);

// `find` gives the material's variable of an EyeVar, null when it has none. Game thread only.
template <class Find>
void storeEyeVars(const EyeVars& vars, Find&& find) {
    const auto store = [&](EyeVar which, const float* values, int count) {
        if (auto* var = find(which)) var->SetVecValue(values, count);
    };
    store(EyeVar::Origin, vars.origin, 3);
    store(EyeVar::Up, vars.up, 3);
    store(EyeVar::IrisU, vars.irisU, 4);
    store(EyeVar::IrisV, vars.irisV, 4);
    store(EyeVar::GlintU, vars.glintU, 4);
    store(EyeVar::GlintV, vars.glintV, 4);
}

// The eyelids of an eyeball (stock 0x180025550): the lids turn with the eye. Each lid's angle comes from its three flexes (raiser, neutral,
// lowerer) and the height each one reaches on the eyeball; the lid's height for the direction the eye looks is written as the weight of the
// flex that moves the lid's vertices. An eyeball marked as not FACS keeps the weights it has. `frame` is the eye's, for the same bone.
void applyEyelidWeights(const MdlEyeball& eyeball, const BoneMatrix& bone, const EyeFrame& frame, std::span<float> weights);

}   // namespace sr
