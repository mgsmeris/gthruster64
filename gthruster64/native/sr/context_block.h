// The state a draw reads that the caller can change between draws (docs/studiorender-rewrite.md 3.4): colour and alpha
// modulation and the material overrides of the GMod-only slots 33 and 47-51. The game thread edits a StudioContext;
// a draw publishes it as an immutable ContextBlock in the frame arena (only when something changed), and jobs read the block.
#pragma once
#include "a2_api.h"

#include <array>
#include <cstdint>
#include <new>

namespace sr {

enum class OverrideType : uint8_t { Normal = 0, BuildShadows = 1, DepthWrite = 2, SsaoDepthWrite = 3 };

// Slots 33, 47, 48 and 49 and the material pick of 0x1800045F0, from the evidence of docs/studiorender-rewrite.md 10.1.
struct OverrideState {
    static constexpr int kIndexed = 32;

    void* global = nullptr;                  // slot 47: replaces the model's materials until it is set to null
    void* forced = nullptr;                  // slot 33
    OverrideType forcedType = OverrideType::Normal;
    void* byIndex[kIndexed] = {};            // slot 48: keyed by the .mdl's texture index
    OverrideType byIndexType[kIndexed] = {};

    // Slot 47: stores the global, and while no forced override is active forces it (or clears the forced one, for null).
    void setGlobal(void* material) {
        global = material;
        if (forcedType == OverrideType::Normal) forceOverride(global, OverrideType::Normal);
    }
    // Slot 33: while the previous type is normal an existing global wins over the argument.
    void forceOverride(void* material, OverrideType type) {
        if (forcedType == OverrideType::Normal && global) material = global;
        forcedType = type;
        forced = material;
    }
    void setByIndex(int index, void* material, OverrideType type) {
        if (index < 0 || index >= kIndexed) return;
        byIndex[index] = material;
        byIndexType[index] = type;
    }
    void resetByIndex() {
        for (int i = 0; i < kIndexed; ++i) {
            byIndex[i] = nullptr;
            byIndexType[i] = OverrideType::Normal;
        }
    }

    // The material one mesh draws with: an override, else the model's own. A depth override (types 2 and 3) with no
    // material draws nothing, which is a null result. Whether stock keeps the by-index choice for the following meshes
    // of the same draw is not established; it is applied to this mesh only.
    void* pick(int textureIndex, void* modelMaterial) const {
        void* chosen = forced;
        OverrideType type = forcedType;
        if (textureIndex >= 0 && textureIndex < kIndexed && byIndex[textureIndex] && type == OverrideType::Normal) {
            chosen = byIndex[textureIndex];
            type = byIndexType[textureIndex];
        }
        if (!chosen && type != OverrideType::DepthWrite && type != OverrideType::SsaoDepthWrite) return modelMaterial;
        return chosen;
    }
};

struct ContextBlock {
    float color[3] = {1, 1, 1};
    float alpha = 1;
    OverrideState overrides;
};

// The game thread's mutable copy. snapshot() returns the block of the current state, allocating a new one only after a change.
class StudioContext {
public:
    void setColorModulation(const float rgb[3]) { color_ = {rgb[0], rgb[1], rgb[2]}; dirty_ = true; }
    void setAlphaModulation(float alpha) { alpha_ = alpha; dirty_ = true; }
    OverrideState& editOverrides() { dirty_ = true; return overrides_; }

    const ContextBlock* snapshot(RenderFront& front) {
        if (dirty_ || !published_) {
            auto* block = new (front.allocFrameData(sizeof(ContextBlock), alignof(ContextBlock))) ContextBlock();
            block->color[0] = color_[0];
            block->color[1] = color_[1];
            block->color[2] = color_[2];
            block->alpha = alpha_;
            block->overrides = overrides_;
            published_ = block;
            publishedFrame_ = front.recordingFrame();
            dirty_ = false;
        } else if (publishedFrame_ != front.recordingFrame()) {
            // A block lives in the frame it was made in; a later frame gets a copy.
            dirty_ = true;
            return snapshot(front);
        }
        return published_;
    }

private:
    std::array<float, 3> color_ = {1, 1, 1};
    float alpha_ = 1;
    OverrideState overrides_;
    bool dirty_ = true;
    const ContextBlock* published_ = nullptr;
    uint64_t publishedFrame_ = 0;
};

}   // namespace sr
