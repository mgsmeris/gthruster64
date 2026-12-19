#include "flex.h"

#include <cmath>

namespace sr {

namespace {

constexpr float kActiveThreshold = 0.001f;
constexpr float kByteToUnit = 0.003921569f;   // stock's constant for speed and side bytes (1/255 rounded to float)

bool nearZero(float weight) { return weight > -kActiveThreshold && weight < kActiveThreshold; }

float controllerWeight(std::span<const float> weights, int controller) {
    return controller >= 0 && static_cast<size_t>(controller) < weights.size() ? weights[static_cast<size_t>(controller)] : 0.0f;
}

}   // namespace

float mapFlexWeight(const FlexRecord& flex, float weight) {
    const float t0 = flex.target[0], t1 = flex.target[1], t2 = flex.target[2], t3 = flex.target[3];
    if (t0 == 0.0f && t1 == 1.0f) return weight;
    if (t0 < weight && weight < t3) {
        if (weight < t1) return (weight - t0) / (t1 - t0);
        if (t2 < weight) return (t3 - weight) / (t3 - t2);
        return 1.0f;
    }
    return 0.0f;
}

FlexActivation activateFlex(const FlexRecord& flex, const FlexWeights& weights) {
    FlexActivation activation;
    activation.weight = mapFlexWeight(flex, controllerWeight(weights.current, flex.flexDesc));
    activation.delayedWeight = mapFlexWeight(flex, controllerWeight(weights.delayed, flex.flexDesc));
    if (flex.flexPair == 0) {
        activation.pairWeight = activation.weight;
        activation.pairDelayedWeight = activation.delayedWeight;
    } else {
        activation.pairWeight = mapFlexWeight(flex, controllerWeight(weights.current, flex.flexPair));
        activation.pairDelayedWeight = mapFlexWeight(flex, controllerWeight(weights.delayed, flex.flexPair));
    }
    activation.active = !(nearZero(activation.weight) && nearZero(activation.delayedWeight) && nearZero(activation.pairWeight) && nearZero(activation.pairDelayedWeight));
    return activation;
}

size_t accumulateFlexes(std::span<const FlexDelta> deltas, std::span<const FlexRecord> records, const FlexWeights& weights, std::span<MorphDelta> out) {
    size_t activeFlexes = 0;
    size_t i = 0;
    while (i < deltas.size()) {
        const uint16_t recordIndex = deltas[i].record;
        size_t end = i;
        while (end < deltas.size() && deltas[end].record == recordIndex) ++end;
        const FlexRecord& flex = records[recordIndex];
        const FlexActivation activation = activateFlex(flex, weights);
        if (activation.active) {
            ++activeFlexes;
            for (size_t d = i; d < end; ++d) {
                const FlexDelta& delta = deltas[d];
                const float speed = static_cast<float>(delta.speed) * kByteToUnit;
                const float own = speed * (activation.weight - activation.delayedWeight) + activation.delayedWeight;
                const float pair = speed * (activation.pairWeight - activation.pairDelayedWeight) + activation.pairDelayedWeight;
                // Stock 0x18000C850 and the wrinkle variant 0x18000CB40 scale the side byte after the subtraction:
                // ((pair - own) * side) * (1/255) + own. Both variants use the same blend and the same operation order.
                const float blended = (pair - own) * static_cast<float>(delta.side) * kByteToUnit + own;
                MorphDelta& target = out[delta.vertex];
                target.position.x = blended * (delta.position.x * flex.scale) + target.position.x;
                target.position.y = blended * (delta.position.y * flex.scale) + target.position.y;
                target.position.z = blended * (delta.position.z * flex.scale) + target.position.z;
                target.normal.x = blended * (delta.normal.x * flex.scale) + target.normal.x;
                target.normal.y = blended * (delta.normal.y * flex.scale) + target.normal.y;
                target.normal.z = blended * (delta.normal.z * flex.scale) + target.normal.z;
                if (flex.wrinkle) target.wrinkle = blended * (delta.wrinkle * flex.scale) + target.wrinkle;
            }
        }
        i = end;
    }
    return activeFlexes;
}

}   // namespace sr
