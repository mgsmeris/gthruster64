// The tone mapping scale of HDR maps as the game thread drives it through IMatRenderContext: the client sets a goal each
// frame from its brightness histogram (viewpostprocess.cpp: SetToneMapScale), and TurnOnToneMapping moves the scale the
// shaders use towards that goal at a rate, once per view. Stock keeps this state in CMatRenderContextBase (fields
// 0x268-0x27C of materialsystem.dll); its functions are slots 148-152 and the internal SetFrameTime (slot 224):
//   ResetToneMappingScale 0x39FC0, SetGoalToneMappingScale 0x3A630, TurnOnToneMapping 0x3AEE0,
//   GetToneMappingScaleLinear 0x37C10, SetFrameTime 0x2F0C0 (queued 0x23040, called from CMaterialSystem::BeginFrame).
// SetToneMappingScaleLinear itself is no part of it: it goes straight to the shader API, and the context only remembers
// the last value it sent, which is what GetToneMappingScaleLinear answers.
//
// One object serves the context the game calls (RenderBackend::context); it is used on the game thread only.
#pragma once
#include <algorithm>
#include <cmath>

#include "mathlib/vector.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"

namespace g64ms {

// The material system's console variables TurnOnToneMapping reads; the client registers the same names, so the engine
// links them and either side's value is the one in use.
struct ToneMapSettings {
    float rate = 1.0f;              // mat_hdr_manual_tonemap_rate
    int algorithm = 1;              // mat_tonemap_algorithm
    float accelerateDown = 3.0f;    // mat_accelerate_adjust_exposure_down
};

class ToneMapSettingsSource {
public:
    virtual ToneMapSettings toneMapSettings() const = 0;

protected:
    ~ToneMapSettingsSource() = default;
};

class ToneMapping {
public:
    ToneMapping(IMaterialSystemHardwareConfig& hardware, const ToneMapSettingsSource* settings)
        : hardware_(hardware), settings_(settings) {}

    // CMaterialSystem::BeginFrame's frame time: how far TurnOnToneMapping moves the scale this frame.
    void setFrameTime(float seconds) { frameTime_ = seconds; }

    // ResetToneMappingScale: jumps to `scale` and makes 1 the goal. Returns the scale for the shader API.
    Vector reset(float scale) {
        current_ = scale;
        goal_ = 1.0f;
        return Vector(scale, scale, scale);
    }

    // SetGoalToneMappingScale: an infinite or NaN goal is ignored.
    void setGoal(float scale) {
        if (std::isfinite(scale)) goal_ = scale;
    }

    // TurnOnToneMapping: false when it changes nothing (no HDR, or no frame time yet); otherwise the scale for the shader
    // API. Upward the scale moves at the rate; downward, when the picture is brighter than the goal, up to
    // accelerateDown times faster, reaching the full factor 1.5 above the goal. The new algorithm doubles the rate and
    // moves at most 1/64 of the way per frame.
    bool advance(Vector& scale) {
        if (hardware_.GetHDRType() == HDR_TYPE_NONE || !(frameTime_ > 0.0f)) return false;
        const ToneMapSettings settings = settings_ ? settings_->toneMapSettings() : ToneMapSettings{};
        float rate = settings.rate;
        if (settings.algorithm == 1) rate += rate;
        if (rate == 0.0f) {
            current_ = goal_;
        } else {
            if (goal_ < current_) {
                const float fastest = settings.accelerateDown * rate;
                const float lerped = rate + (current_ - goal_) * (fastest - rate) * (1.0f / 1.5f);
                rate = (std::min)(lerped, fastest);
            }
            float step = rate * frameTime_;
            if (settings.algorithm == 1) step = (std::min)(step, 1.0f / 64.0f);
            step = std::clamp(step, 0.0f, 1.0f);
            const float next = (1.0f - step) * current_ + step * goal_;
            current_ = std::isfinite(next) ? next : goal_;
        }
        scale = Vector(current_, current_, current_);
        return true;
    }

    // What SetToneMappingScaleLinear last sent, which GetToneMappingScaleLinear answers (1 without HDR).
    void noteSent(const Vector& scale) { lastSent_ = scale; }
    Vector lastSent() const {
        return hardware_.GetHDRType() == HDR_TYPE_NONE ? Vector(1.0f, 1.0f, 1.0f) : lastSent_;
    }

private:
    IMaterialSystemHardwareConfig& hardware_;
    const ToneMapSettingsSource* settings_;
    float frameTime_ = 0.0f;
    float current_ = 1.0f;
    float goal_ = 1.0f;
    Vector lastSent_ = Vector(1.0f, 1.0f, 1.0f);
};

}   // namespace g64ms
