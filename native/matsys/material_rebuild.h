// A change of the shader configuration (HDR, shader detail, specularity, bump mapping, ...) applied without holding a frame.
//
// Every material's shader state depends on it, and the shader calls that make the state run one at a time (ShaderSystem's entry lock),
// so rebuilding a big map's materials at once stops the game for about 0.1 s. Here each frame builds a few milliseconds' worth of
// replacements beside the states the frames are drawn with. The material system shows the shaders the new configuration only while a
// step builds (system_config.cpp), and the old one while frames are drawn: a frame is wholly in the old state until the last
// replacement is ready, and then every material changes between two frames. What was replaced is freed over the frames after.
//
// Game thread only. The caller of build and adopt has drained the render queue and paused the material load jobs.
#pragma once
#include <chrono>
#include <cstdint>

#include "material.h"
#include "material_dict.h"

namespace g64ms {

class MaterialRebuild {
public:
    using Clock = std::chrono::steady_clock;

    // A new configuration. Replacements built for an earlier one that never went in are built again.
    void start() {
        const bool first = state_ != State::Building;
        if (++generation_ == 0) ++generation_;   // 0 marks a material without a replacement
        if (first) {
            firstNewMaterial_ = Material::nextSerial();
            Material::watchVarChanges(generation_);   // stays through further changes: nothing set since the first may be lost
        }
        state_ = State::Building;
        cursor_ = kBeforeFirst;
    }
    // The change was taken back or done another way: what is built is only freed.
    void abandon() {
        if (state_ != State::Building) return;
        Material::watchVarChanges(0);
        state_ = State::Freeing;
        cursor_ = kBeforeFirst;
    }
    bool building() const { return state_ == State::Building; }
    bool freeing() const { return state_ == State::Freeing; }

    // Builds replacements until `deadline`; true once every material that needs one has it.
    bool build(MaterialDict& dict, Clock::time_point deadline) {
        // The first pass goes through the handles over several steps. A material loaded meanwhile may have taken a handle already
        // passed, so the pass that finds nothing left to do has started at the first handle, within this step.
        bool wholePass = cursor_ == kBeforeFirst;
        for (;;) {
            Material* material = nextMaterial(dict);
            if (!material) {
                if (wholePass) return true;
                wholePass = true;
                continue;
            }
            if (!material->needsReplacement(generation_) || keepsItsVars(*material)) continue;
            material->buildReplacement(generation_);
            if (Clock::now() >= deadline) return false;
        }
    }

    // Puts every replacement in.
    void adopt(MaterialDict& dict) {
        cursor_ = kBeforeFirst;
        while (Material* material = nextMaterial(dict)) {
            if (material->adoptReplacement(generation_) || !material->needsReplacement(generation_) || !keepsItsVars(*material)) continue;
            material->Uncache(true);
            material->Precache();
        }
        Material::watchVarChanges(0);
        state_ = State::Freeing;
    }

    // Frees replaced states until `deadline`.
    void free(MaterialDict& dict, Clock::time_point deadline) {
        while (Material* material = nextMaterial(dict))
            if (material->dropReplacement() && Clock::now() >= deadline) return;
        state_ = State::Idle;
    }

private:
    enum class State { Idle, Building, Freeing };
    static constexpr MaterialHandle kBeforeFirst = kInvalidMaterial;

    // A material made from a tree since the change was asked for holds what its maker has set on it, which the tree does not have.
    bool keepsItsVars(const Material& material) const { return material.IsManuallyCreated() && material.serial() >= firstNewMaterial_; }

    // The material after the cursor, which moves to it; null (and the cursor before the first) at the end.
    Material* nextMaterial(MaterialDict& dict) {
        for (;;) {
            cursor_ = cursor_ == kBeforeFirst ? dict.first() : dict.next(cursor_);
            if (cursor_ == kInvalidMaterial) return nullptr;
            if (Material* material = dict.at(cursor_)) return material;
        }
    }

    State state_ = State::Idle;
    uint32_t generation_ = 0;
    uint64_t firstNewMaterial_ = 0;
    MaterialHandle cursor_ = kBeforeFirst;
};

}   // namespace g64ms
