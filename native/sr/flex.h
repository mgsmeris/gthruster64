// The weight stage of flexing, in the arithmetic of the stock hardware-morph path (studiorender.dll 13B30 ProcessFlexedMesh_SO,
// 0C850 and 26140): which flexes are active, and the sparse per-vertex delta they add up to.
//
// Stock evaluates the same sum on the CPU and uploads the touched vertices to the morph. Here the weight stage stays on
// the CPU (`activeFlexWeights` is what a job computes and hands to the GPU accumulate) and `accumulateFlexes` is the
// CPU fallback and the reference the GPU result is compared with.
#pragma once
#include "model_data.h"

#include <span>

namespace sr {

// Controller weights of one draw, as the caller passes them: the current ones and the delayed ones (stock FlexWeights_t).
struct FlexWeights {
    std::span<const float> current;
    std::span<const float> delayed;
};

// The weights a flex applies to its vertices: the controller weight and its delayed one, and those of the pair
// controller (equal to the first two when the flex has no pair), each mapped through the flex's ramp.
struct FlexActivation {
    float weight, delayedWeight, pairWeight, pairDelayedWeight;
    bool active = false;             // false when all four are within 0.001 of zero: the flex adds nothing
};

// Stock 26140: ramp from target0 up to target1, flat to target2, down to target3; the identity when target0 is 0 and target1 is 1.
float mapFlexWeight(const FlexRecord& flex, float weight);

FlexActivation activateFlex(const FlexRecord& flex, const FlexWeights& weights);

struct MorphDelta {
    Vec3 position, normal;
    float wrinkle = 0;
};

// Adds the active flexes' deltas of one group into `out` (indexed by the group's vertex run; the caller zeroes it).
// Returns the number of flexes that were active. Operation order is stock's: speed blends the current and delayed
// weights, side blends the flex and its pair, and the delta is multiplied by the blended weight and then by the scale.
size_t accumulateFlexes(std::span<const FlexDelta> deltas, std::span<const FlexRecord> records, const FlexWeights& weights, std::span<MorphDelta> out);

}   // namespace sr
