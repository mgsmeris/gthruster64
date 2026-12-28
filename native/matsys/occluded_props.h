// Occlusion culling of static props (shaderapi_occluded_props, docs/hiz-occlusion.md), the material system's part, on the game
// thread: it marks where the main view's world depth is captured, takes the captures the renderer hands back, and answers the
// studio renderer whether a static prop is hidden. Owned by the studio services.
#pragma once
#include <chrono>
#include <cstdint>

#include "../render/occluder_pyramid.h"
#include "software_occlusion.h"

namespace g64ms {

class FrameBuffer;
class QueuedRenderContext;
class RenderQueue;

class OccludedProps {
public:
    // Marks where `context` says the world of a scene view begins, and the capture where it ends, into `queue`'s frames.
    void attach(RenderQueue& queue, QueuedRenderContext& context);
    void detach(QueuedRenderContext& context);
    // Where the world of the scene view being recorded ends (the first brush entity, else the first model): the first such call
    // after its first world surface marks the capture of the depth drawn so far into `buffer`. Not where a capture cannot help: the eye is
    // not where the view had it in the last frame, that frame asked about hardly any prop, or the grids of software() hide enough.
    void markCapture(FrameBuffer& buffer, const QueuedRenderContext& context, uint64_t frame);
    // The capture the answers of the current frame come from (the tests' view).
    const occlusion::Pyramid& pyramid() const { return pyramid_; }
    // The grid of the frame's own world (shaderapi_software_occlusion), asked before the captures (the tests' view).
    SoftwareOcclusion& software() { return software_; }
    // Whether hidden() can answer true now.
    bool culls() const;
    // Whether the static prop is hidden in the view `context` records now; `modelPass` counts it.
    bool hidden(const QueuedRenderContext& context, uint64_t frame, const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], bool modelPass);

private:
    static constexpr std::chrono::seconds kReportInterval{10};
    static constexpr uint32_t kFewestAsked = 8;     // a capture costs the GPU about 0.3 ms
    static constexpr size_t kViews = 4;             // scene views of a frame whose eyes are kept

    struct Counts {
        uint64_t tested = 0, culled = 0, noCapture = 0, moved = 0, edge = 0, nearOccluder = 0;
        uint64_t captures = 0, framesWithCapture = 0, ageSum = 0;
        uint64_t tooOld = 0, marks = 0, unhelpful = 0;
        double gpuMicroseconds = 0.0;
    };

    struct ViewEye {
        uint64_t frame = ~0ull;
        float at[3] = {};
    };

    bool captureHelps(const QueuedRenderContext& context, uint64_t frame);
    void adopt(uint64_t frame);
    void count(occlusion::Verdict verdict);
    void report();

    static void worldBegins(void* self, QueuedRenderContext& context);
    static void worldEnds(void* self, QueuedRenderContext& context);

    RenderQueue* queue_ = nullptr;
    SoftwareOcclusion software_;
    occlusion::Pyramid pyramid_;
    uint64_t markedClears_ = 0;         // the depth clear the last capture was marked after (none before the first)
    uint64_t adoptedFrame_ = ~0ull;     // the game frame the current capture was taken for
    uint32_t asked_ = 0;                // model passes asked about in that frame
    uint32_t askedBefore_ = 0;          // and in the frame before it
    ViewEye eyes_[kViews];              // where each scene view of a frame had its eye last
    uint64_t mainWorldFrame_ = ~0ull;   // the last frame whose main view's world has begun
    uint64_t refusedBefore_[2] = {};    // Sa12OccluderRefusals at the last report
    Counts counts_;
    std::chrono::steady_clock::time_point nextReport_{};
};

}   // namespace g64ms
