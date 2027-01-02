// When frames are generated between those of the game (sa12/frame_generation_api.h): the decision for each frame, from what the
// renderer knows about it. Plain logic without Direct3D, so the offline test drives it with a clock of its own.
//
// Three answers, because switching AMD's swap chain on or off waits for every picture on its way and starts or ends its threads:
// a frame that cannot be used for a moment is only held (shown alone), and generation is switched off when such frames go on.
// A generated picture needs two frames that continue each other, so the first one after a pause or a cut is a reset: AMD's
// runtime repeats the real picture then. A cut that is recognised wrongly therefore costs one repeated picture and nothing else.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "../sa12/frame_generation_api.h"

namespace g64fg {

struct PolicyInput {
    uint64_t nowNs;
    bool optionOn, chainReady, generatorReady;
    bool sceneFinished, viewValid;
    bool motionReady;               // the motion pass can run and the depth can be read
    bool interfaceBeforeScene;      // something 2D was drawn before the scene: a model in a menu, not the world
    // Something that is not interface was drawn over the whole finished scene, so that nothing of the generated picture would be
    // seen. Decided at the scene's end, before this frame's interface is drawn: what the frame before did.
    bool screenCoveredAfterScene;
    bool windowInFront;             // and not minimised
    bool vsync;
    uint32_t refreshHz;             // of the monitor that shows the window, rounded to the nearest; 0: unknown
    float eye[3], forward[3], verticalFov;      // world units, an axis of length 1, radians; read when viewValid
};

struct PolicyOutput {
    G64FgMode mode;
    bool reset;                     // with Generate: the frame before does not continue into this one
    const char* reason;             // why nothing is generated; a literal, empty with Generate
};

// For one thread, the one that presents.
class Policy {
public:
    // Once per Present, also while the option is off: at the scene's end, or before Present in a frame without a scene.
    PolicyOutput frame(const PolicyInput& in);
    // The chain, the generator or the device was made again: the next generated frame has none before it. A failure stays.
    void restart();
    // A call of the runtime failed: Off until the option is switched off and on. `reason` is a literal.
    void fail(const char* reason);
    // The shortest time between two of the game's frames, so that both pictures can be shown; 0: no limit. None after a frame without
    // a scene either: a loading screen is not to wait for the frames until generation ends.
    uint64_t capNanoseconds() const { return running_ && sceneShown_ && !vsync_ ? static_cast<uint64_t>(pacedFrameNs(refreshHz_)) : 0; }

private:
    static constexpr double kSecond = 1e9;

    // Half of a slower monitor's rate is further below the 60 frames AMD made its generator for than a picture can bear.
    static constexpr uint32_t kLowestRefreshHz = 100;
    // The game's own rate. 1 % of tolerance to start: a limiter set to 60 gives a little less than 60.
    static constexpr double kStartFrameNs = kSecond / 60 * 1.01, kStopFrameNs = kSecond / 55;
    static constexpr double kFastBeforeStartNs = 3 * kSecond, kSlowBeforeStopNs = 2 * kSecond;
    // Generating costs frame time itself. Where that alone takes the game below the limit it would start and stop for ever, so each
    // such stop doubles the time before the next start, until it has run well for a while.
    static constexpr double kLongestBeforeStartNs = 60 * kSecond, kRunsWellNs = 60 * kSecond;
    // AMD's documentation: real frames slightly below half the output rate. Exactly half lets timing errors add up to a queue.
    static constexpr double kPaceMargin = 1.025;
    // On monitors up to 112 Hz that pace is itself below 55 fps. The game is too slow there when it falls behind the pace.
    static constexpr double kBehindPace = 1.05;
    // The rate is an average over about this time: one hitch is no slow game.
    static constexpr double kAverageNs = 0.5 * kSecond;
    static constexpr double kLongestFrameNs = 0.1 * kSecond;   // a longer one is a pause: nothing in between is worth showing

    static constexpr uint32_t kScenesBeforeStart = 8;
    // Frames without a usable scene: each weighs as much as four good ones, and eight in a row end it. The weight is what ends a
    // pattern of every second or third frame too, in which every generated picture would be a repeated one.
    static constexpr uint32_t kUnusableWeight = 4, kUnusableLimit = 8 * kUnusableWeight;

    // A cut: further than anything moves in a frame, and by far more than the speed so far, so that a fast vehicle is none.
    static constexpr float kCutDistance = 200, kCutSpeedUp = 4;
    static constexpr float kCutTurnCosine = 0.70710678f;        // 45 degrees
    static constexpr float kCutZoom = 1.3f;

    struct View { float eye[3]{}, forward[3]{}, verticalFov = 0; double unitsPerNs = 0; };

    static double pacedFrameNs(uint32_t refreshHz) { return 2 * kSecond / refreshHz * kPaceMargin; }
    double measureRate(uint64_t nowNs);
    const char* unavailable(const PolicyInput& in) const;
    static const char* unusable(const PolicyInput& in);
    bool takeView(const PolicyInput& in, double frameNs);
    bool tooSlow(uint32_t refreshHz, double frameNs);
    PolicyOutput off(const char* reason);

    const char* failure_ = nullptr;
    bool running_ = false, continues_ = false;      // continues_: the frame before was generated from
    bool vsync_ = false, sceneShown_ = false;       // in the last frame
    uint32_t refreshHz_ = 0;

    uint64_t lastNs_ = 0;
    double recentNs_ = 0, recentFrames_ = 0;        // older frames fade out of both
    double averageNs_ = 0;                          // 0: nothing measured yet
    double fastNs_ = 0, slowNs_ = 0, runningNs_ = 0;
    double waitBeforeStartNs_ = kFastBeforeStartNs;

    uint32_t scenes_ = 0, unusableWeight_ = 0;
    bool viewKnown_ = false;
    View view_;
};

inline PolicyOutput Policy::frame(const PolicyInput& in) {
    const double frameNs = measureRate(in.nowNs);
    vsync_ = in.vsync;
    sceneShown_ = in.sceneFinished;
    refreshHz_ = in.refreshHz;
    if (!in.optionOn) failure_ = nullptr;

    const char* const unusableScene = unusable(in);
    scenes_ = unusableScene ? 0 : (std::min)(scenes_ + 1, kScenesBeforeStart);
    bool cut = true;
    if (unusableScene) viewKnown_ = false;
    else cut = takeView(in, frameNs);

    if (const char* reason = unavailable(in)) return off(reason);
    if (!running_) {
        if (unusableScene) return off(unusableScene);
        if (averageNs_ > kStartFrameNs) return off("the game runs below 60 fps");
        if (fastNs_ < waitBeforeStartNs_ || scenes_ < kScenesBeforeStart) return off("waiting for a steady 60 fps");
        running_ = true;
        unusableWeight_ = 0;
        slowNs_ = runningNs_ = 0;
    }
    else {
        runningNs_ += frameNs;
        if (runningNs_ >= kRunsWellNs) waitBeforeStartNs_ = kFastBeforeStartNs;
        if (tooSlow(in.refreshHz, frameNs)) {
            waitBeforeStartNs_ = (std::min)(2 * waitBeforeStartNs_, kLongestBeforeStartNs);
            fastNs_ = 0;
            return off("the game fell below 55 fps");
        }
    }

    if (unusableScene) {
        unusableWeight_ += kUnusableWeight;
        if (unusableWeight_ >= kUnusableLimit) return off(unusableScene);
        continues_ = false;
        return { G64FgMode::Hold, false, unusableScene };
    }
    if (unusableWeight_) unusableWeight_--;
    const bool reset = !continues_ || cut || frameNs > kLongestFrameNs;
    continues_ = true;
    return { G64FgMode::Generate, reset, "" };
}

inline void Policy::restart() {
    running_ = continues_ = viewKnown_ = false;
    scenes_ = 0;
}

inline void Policy::fail(const char* reason) {
    failure_ = reason;
    running_ = continues_ = false;
}

inline PolicyOutput Policy::off(const char* reason) {
    running_ = continues_ = false;
    return { G64FgMode::Off, false, reason };
}

// The time since the frame before, and how long the average has been on either side of the limits.
inline double Policy::measureRate(uint64_t nowNs) {
    const double frameNs = lastNs_ && nowNs > lastNs_ ? static_cast<double>(nowNs - lastNs_) : 0;
    lastNs_ = nowNs;
    if (!frameNs) return 0;
    // a pause counts as one long frame, not as the minute a map took to load
    const double counted = (std::min)(frameNs, kLongestFrameNs);
    const double kept = kAverageNs / (kAverageNs + counted);
    recentNs_ = recentNs_ * kept + counted;
    recentFrames_ = recentFrames_ * kept + 1;
    averageNs_ = recentNs_ / recentFrames_;
    fastNs_ = averageNs_ <= kStartFrameNs ? fastNs_ + counted : 0;
    return frameNs;
}

inline bool Policy::tooSlow(uint32_t refreshHz, double frameNs) {
    const double limitNs = (std::max)(kStopFrameNs, pacedFrameNs(refreshHz) * kBehindPace);
    slowNs_ = averageNs_ > limitNs ? slowNs_ + (std::min)(frameNs, kLongestFrameNs) : 0;
    return slowNs_ >= kSlowBeforeStopNs;
}

// The reasons outside the scene, which end generation at once.
inline const char* Policy::unavailable(const PolicyInput& in) const {
    if (!in.optionOn) return "switched off";
    if (failure_) return failure_;
    if (!in.chainReady) return "takes effect after a restart of the game";
    if (!in.generatorReady) return "being prepared";
    if (!in.refreshHz) return "the monitor's refresh rate is unknown";
    if (in.refreshHz < kLowestRefreshHz) return "the monitor shows fewer than 100 pictures a second";
    if (!in.windowInFront) return "the game is not in front";
    return nullptr;
}

inline const char* Policy::unusable(const PolicyInput& in) {
    if (!in.sceneFinished || !in.viewValid || in.interfaceBeforeScene) return "no 3D scene";
    if (in.screenCoveredAfterScene) return "an effect covers the whole picture";
    if (!in.motionReady) return "the motion of the scene is not known";
    return nullptr;
}

// Remembers the view; true when it does not continue the one before.
inline bool Policy::takeView(const PolicyInput& in, double frameNs) {
    const View before = view_;
    const bool known = viewKnown_;
    std::copy_n(in.eye, 3, view_.eye);
    std::copy_n(in.forward, 3, view_.forward);
    view_.verticalFov = in.verticalFov;
    viewKnown_ = true;
    if (!known) {
        view_.unitsPerNs = 0;
        return true;
    }

    const float moved = std::hypot(in.eye[0] - before.eye[0], in.eye[1] - before.eye[1], in.eye[2] - before.eye[2]);
    const float turnCosine = in.forward[0] * before.forward[0] + in.forward[1] * before.forward[1] + in.forward[2] * before.forward[2];
    const float zoom = (std::max)(in.verticalFov, before.verticalFov) / (std::min)(in.verticalFov, before.verticalFov);
    // as a speed: after a long frame a steady vehicle has moved further
    const bool jumped = moved > kCutDistance && moved > kCutSpeedUp * before.unitsPerNs * frameNs;
    if (frameNs) view_.unitsPerNs = moved / frameNs;
    return jumped || turnCosine < kCutTurnCosine || zoom > kCutZoom;
}

}  // namespace g64fg
