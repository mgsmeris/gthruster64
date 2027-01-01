// The state a draw reads that the caller can change between draws (docs/studiorender-rewrite.md 3.4): colour and alpha
// modulation, the material overrides of slots 33 and 47-51, the lighting, the view and the configuration. The game
// thread edits a StudioContext; a draw publishes it as an immutable ContextBlock in the frame arena (only when something
// changed), and jobs read the block.
#pragma once
#include "a2_api.h"
#include "gmod/istudiorender_gmod.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <new>

namespace sr {

// Slots 33, 47, 48 and 49 and the material pick of 0x1800045F0, from the evidence of docs/studiorender-rewrite.md 10.1.
// The pick reads the context and writes nothing back (checked in 11.4), so a by-index choice never reaches the next mesh.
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

    static bool writesDepth(OverrideType type) { return type == OverrideType::DepthWrite || type == OverrideType::SsaoDepthWrite; }
    struct Choice {
        void* material;
        OverrideType type;
    };
    // The material one mesh draws with: an override, else the model's own. Under a depth override (types 2 and 3) the
    // drawer takes a depth material of the renderer in its place (RenderFront::depthMaterial), so its result may be null.
    void* pick(int textureIndex, void* modelMaterial) const { return choose(textureIndex, modelMaterial).material; }
    // The same with the kind of override it is; Normal for the model's own material.
    Choice choose(int textureIndex, void* modelMaterial) const {
        void* chosen = forced;
        OverrideType type = forcedType;
        if (textureIndex >= 0 && textureIndex < kIndexed && byIndex[textureIndex] && type == OverrideType::Normal) {
            chosen = byIndex[textureIndex];
            type = byIndexType[textureIndex];
        }
        if (!chosen && !writesDepth(type)) return {modelMaterial, OverrideType::Normal};
        return {chosen, type};
    }
    // Whether nothing of the model's own materials shows: a depth pass draws with their holes and their sway.
    bool hidesModelMaterials() const { return forced && !writesDepth(forcedType); }
    // The material a typed override stands in front of: the one set for the texture, else the model's own.
    void* behind(int textureIndex, void* modelMaterial) const {
        return textureIndex >= 0 && textureIndex < kIndexed && byIndex[textureIndex] ? byIndex[textureIndex] : modelMaterial;
    }
};

// Slots 16-18: the ambient cube (six Vector4D, stock keeps them at ctx+0x78) and the local lights (ctx+0xD8).
struct LightingState {
    Vec4 ambientCube[kAmbientCubeSides] = {};
    int32_t lightCount = 0;
    LightDesc lights[kMaxLocalLights] = {};
};

// Slots 13 and 19: stock keeps them at ctx+0x3C and ctx+0x48.
struct ViewState {
    Vec3 origin = {}, right = {}, up = {}, planeNormal = {};
    Vec3 eyeTarget = {};
};

struct ContextBlock {
    float color[3] = {1, 1, 1};
    float alpha = 1;
    OverrideState overrides;
    ViewState view;
    StudioRenderConfig config = {};
};

// The game thread's mutable copy. snapshot() returns the block of the current state, allocating a new one only after a change.
// The lighting is not in the block: it is another for nearly every entity, and the jobs do not read it (the front sets it on its context).
class StudioContext {
public:
    void setColorModulation(const float rgb[3]) {
        if (std::memcmp(block_.color, rgb, sizeof block_.color) == 0) return;   // the same for most props: no new block for them
        block_.color[0] = rgb[0]; block_.color[1] = rgb[1]; block_.color[2] = rgb[2]; dirty_ = true;
    }
    void setAlphaModulation(float alpha) {
        if (std::memcmp(&block_.alpha, &alpha, sizeof alpha) == 0) return;
        block_.alpha = alpha;
        dirty_ = true;
    }
    void setEyeTarget(const Vec3& target) {
        if (std::memcmp(&block_.view.eyeTarget, &target, sizeof target) == 0) return;
        editView().eyeTarget = target;
    }
    OverrideState& editOverrides() { dirty_ = true; return block_.overrides; }
    LightingState& editLighting() { return lighting_; }
    ViewState& editView() { dirty_ = true; return block_.view; }
    StudioRenderConfig& editConfig() { dirty_ = true; return block_.config; }

    const ContextBlock& current() const { return block_; }
    const LightingState& lighting() const { return lighting_; }

    const ContextBlock* snapshot(RenderFront& front) {
        if (dirty_ || !published_ || publishedFrame_ != front.recordingFrame()) {
            // A block lives in the frame it was made in; a later frame gets a copy.
            published_ = new (front.allocFrameData(sizeof(ContextBlock), alignof(ContextBlock))) ContextBlock(block_);
            publishedFrame_ = front.recordingFrame();
            dirty_ = false;
        }
        return published_;
    }

private:
    ContextBlock block_;
    LightingState lighting_;
    bool dirty_ = true;
    const ContextBlock* published_ = nullptr;
    uint64_t publishedFrame_ = 0;
};

}   // namespace sr
