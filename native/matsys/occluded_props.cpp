#include "occluded_props.h"

#include <cstring>

#include "diag.h"
#include "frame_buffer.h"
#include "queued_context.h"
#include "render_queue.h"

extern "C" bool Sa12OccludedProps();
extern "C" void Sa12CaptureOccluderDepth(const float view[16], const float projection[16], uint64_t frame, uint32_t sceneView);
extern "C" bool Sa12TakeOccluderDepth(occlusion::Capture* out);

namespace g64ms {

namespace {

// The capture as a command of the frame: serial (the default kind), so it never falls inside a parallel draw run.
struct CaptureMark {
    float view[16];
    float projection[16];
    uint64_t frame;
    uint32_t sceneView;
};

void runCapture(void*, const void* payload) {
    const auto* mark = static_cast<const CaptureMark*>(payload);
    Sa12CaptureOccluderDepth(mark->view, mark->projection, mark->frame, mark->sceneView);
}

}   // namespace

void OccludedProps::attach(RenderQueue& queue, QueuedRenderContext& context) {
    queue_ = &queue;
    context.setWorldEndHook(&worldEnds, this);
    software_.attach(context);
}

void OccludedProps::detach(QueuedRenderContext& context) {
    context.setWorldEndHook(nullptr, nullptr);
    software_.detach(context);
    queue_ = nullptr;
}

void OccludedProps::worldEnds(void* self, QueuedRenderContext& context) {
    auto& props = *static_cast<OccludedProps*>(self);
    props.software_.worldEnds(context);
    if (props.queue_) props.markCapture(props.queue_->recording(), context, props.queue_->frameNumber());
}

void OccludedProps::markCapture(FrameBuffer& buffer, const QueuedRenderContext& context, uint64_t frame) {
    // Source draws a view's world with the identity model matrix, then its brush entities, then the models: the depth up to the
    // first brush entity holds nothing that moves. The first model is the mark when no brush entity came first. A view is marked
    // once per clear of the back buffer's depth; the later of two in a frame (the 3D skybox, then the main view) is handed back.
    if (context.sceneDepthClears() == markedClears_ || !Sa12OccludedProps() || !context.recordsSceneView()) return;
    markedClears_ = context.sceneDepthClears();
    const sa12::Transforms& transforms = context.transforms();
    auto* mark = buffer.append<CaptureMark>(&runCapture);
    std::memcpy(mark->view, transforms.Top(sa12::Transforms::View).F(), sizeof mark->view);
    std::memcpy(mark->projection, transforms.Top(sa12::Transforms::Projection).F(), sizeof mark->projection);
    mark->frame = frame;
    mark->sceneView = context.sceneViewInFrame();
}

bool OccludedProps::enabled() { return SoftwareOcclusion::enabled() || Sa12OccludedProps(); }

bool OccludedProps::hidden(const QueuedRenderContext& context, uint64_t frame, const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4],
                           bool modelPass) {
    const bool software = SoftwareOcclusion::enabled(), captures = Sa12OccludedProps();
    if (!(software || captures) || !context.recordsSceneView()) return false;
    // The frame's own world first: it holds for a moving eye. The captures are finer and see displacements, so while the eye
    // stands still they may still hide what the grid could not.
    if (software && software_.test(context, boxMin, boxMax, modelToWorld, modelPass) == SoftwareOcclusion::Answer::Hidden) return true;
    if (!captures) return false;
    if (frame != adoptedFrame_) adopt(frame);
    // Only the view the capture was made of: the 3D skybox's props are drawn from a camera of its own, which could stand where the
    // main view's eye was.
    occlusion::Verdict verdict = occlusion::Verdict::CameraMoved;
    if (!pyramid_.Valid()) verdict = occlusion::Verdict::NoCapture;
    else if (pyramid_.Current().sceneView == context.sceneViewInFrame()) {
        float eye[3];
        occlusion::EyeOf(context.transforms().Top(sa12::Transforms::View).F(), eye);
        verdict = pyramid_.Test(boxMin, boxMax, modelToWorld, eye, frame);
    }
    if (modelPass) count(verdict);
    return verdict == occlusion::Verdict::Hidden;
}

// Once per frame: the newest capture, kept for the whole frame so that a prop's model, decal and shadow calls agree.
void OccludedProps::adopt(uint64_t frame) {
    adoptedFrame_ = frame;
    occlusion::Capture capture;
    if (Sa12TakeOccluderDepth(&capture)) {
        const occlusion::Capture& current = pyramid_.Current();
        if (!pyramid_.Valid() || capture.frame != current.frame || capture.texels != current.texels) {
            pyramid_.Adopt(capture);
            counts_.captures++;
            counts_.gpuMicroseconds += capture.gpuMicroseconds;
        }
        counts_.framesWithCapture++;
        counts_.ageSum += frame - capture.frame;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < nextReport_) return;
    if (nextReport_ != std::chrono::steady_clock::time_point{}) report();
    nextReport_ = now + kReportInterval;
}

void OccludedProps::count(occlusion::Verdict verdict) {
    switch (verdict) {
    case occlusion::Verdict::Visible: counts_.tested++; break;
    case occlusion::Verdict::Hidden: counts_.tested++; counts_.culled++; break;
    case occlusion::Verdict::NoCapture: counts_.noCapture++; break;
    case occlusion::Verdict::CameraMoved: counts_.moved++; break;
    case occlusion::Verdict::Edge: counts_.edge++; break;
    case occlusion::Verdict::NearOccluder: counts_.nearOccluder++; break;
    }
}

void OccludedProps::report() {
    const Counts& c = counts_;
    if (c.tested + c.noCapture + c.moved + c.edge + c.nearOccluder != 0) {
        Note("occluded props in the last 10 s: %llu tested, %llu culled (%.1f %%); skipped: %llu no capture, %llu camera moved or another view, "
             "%llu at the screen edge or near plane, %llu near occluder; %llu captures, mean age %.1f frames, capture pass %.3f ms GPU",
             (unsigned long long)c.tested, (unsigned long long)c.culled, c.tested ? 100.0 * double(c.culled) / double(c.tested) : 0.0,
             (unsigned long long)c.noCapture, (unsigned long long)c.moved, (unsigned long long)c.edge, (unsigned long long)c.nearOccluder,
             (unsigned long long)c.captures, c.framesWithCapture ? double(c.ageSum) / double(c.framesWithCapture) : 0.0,
             c.captures ? c.gpuMicroseconds / double(c.captures) / 1000.0 : 0.0);
    }
    counts_ = Counts{};
}

}   // namespace g64ms
