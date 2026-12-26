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
EyeVars computeEyeVars(const MdlEyeball& eyeball, const BoneMatrix& bone, const ViewState& view, const StudioRenderConfig& config);

// For both kinds of IMaterial, the game's and ours. Game thread only.
template <class Material>
void storeEyeVars(Material& material, const EyeVars& vars) {
    static unsigned int tokens[6] = {};
    const auto store = [&](const char* name, unsigned int& token, const float* values, int count) {
        if (auto* var = material.FindVarFast(name, &token)) var->SetVecValue(values, count);
    };
    store("$eyeorigin", tokens[0], vars.origin, 3);
    store("$eyeup", tokens[1], vars.up, 3);
    store("$irisu", tokens[2], vars.irisU, 4);
    store("$irisv", tokens[3], vars.irisV, 4);
    store("$glintu", tokens[4], vars.glintU, 4);
    store("$glintv", tokens[5], vars.glintV, 4);
}

template <class Material>
auto* eyeGlintVar(Material& material) {
    static unsigned int token = 0;
    return material.FindVarFast("$glint", &token);
}

template <class Texture, class Material>
void storeEyeGlint(Material& material, TextureHandle glint) {
    if (auto* var = eyeGlintVar(material)) var->SetTextureValue(static_cast<Texture*>(glint));
}

// The eyelids of an eyeball (stock 0x180025550): the lids turn with the eye. Each lid's angle comes from its three flexes (raiser, neutral,
// lowerer) and the height each one reaches on the eyeball; the lid's height for the direction the eye looks is written as the weight of the
// flex that moves the lid's vertices. An eyeball marked as not FACS keeps the weights it has. `frame` is the eye's, for the same bone.
void applyEyelidWeights(const MdlEyeball& eyeball, const BoneMatrix& bone, const EyeFrame& frame, std::span<float> weights);

}   // namespace sr
