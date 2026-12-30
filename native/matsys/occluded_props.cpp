#include "occluded_props.h"

#include <cmath>
#include <cstring>

#include "../sa12/gpu_passes.h"
#include "diag.h"
#include "frame_buffer.h"
#include "queued_context.h"
#include "render_queue.h"

extern "C" bool Sa12OccludedProps();
extern "C" void Sa12CaptureOccluderDepth(const float view[16], const float projection[16], uint64_t frame, uint32_t sceneView);
extern "C" bool Sa12TakeOccluderDepth(occlusion::Capture* out);
extern "C" void Sa12OccluderRefusals(uint64_t* sceneEnded, uint64_t* foreignDepth);
extern "C" void Sa12MainWorldAhead();
extern "C" void Sa12WorldBegins(bool mainWorld);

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

// Serial for the same reason: it changes what the renderer takes a later draw for.
struct WorldMark {
    bool mainWorld;
};

void runWorldBegins(void*, const void* payload) { Sa12WorldBegins(static_cast<const WorldMark*>(payload)->mainWorld); }

}   // namespace

void OccludedProps::attach(RenderQueue& queue, QueuedRenderContext& context) {
    queue_ = &queue;
    context.setWorldHooks(&worldBegins, &worldEnds, this);
    software_.attach(context);
}

void OccludedProps::detach(QueuedRenderContext& context) {
    context.setWorldHooks(nullptr, nullptr, nullptr);
    software_.detach(context);
    queue_ = nullptr;
}

// The renderer ends the scene, with the passes over it, at the first two-dimensional draw after the scene's own. A sky hook of a script
// may draw one before the world, so the renderer is told at the start of the buffer that the main view's world is still to come. A view
// drawn later, such as one in a panel, is not announced: the interface before it stays the interface.
void OccludedProps::worldBegins(void* self, QueuedRenderContext& context) {
    auto& props = *static_cast<OccludedProps*>(self);
    if (!props.queue_) return;
    FrameBuffer& buffer = props.queue_->recording();
    const uint64_t frame = props.queue_->frameNumber();
    const sa12::M4& projection = context.transforms().Top(sa12::Transforms::Projection);
    const bool mainWorld = props.mainWorldFrame_ != frame && !sa12::IsSkyboxProjection(projection.m[2][2], projection.m[3][2], projection.m[2][3]);
    if (mainWorld) {
        props.mainWorldFrame_ = frame;
        buffer.prepareFirst([](void*, void*) { Sa12MainWorldAhead(); }, nullptr);
    }
    buffer.append<WorldMark>(&runWorldBegins)->mainWorld = mainWorld;
}

void OccludedProps::worldEnds(void* self, QueuedRenderContext& context) {
    auto& props = *static_cast<OccludedProps*>(self);
    props.software_.worldEnds(context);
    if (props.queue_) props.markCapture(props.queue_->recording(), context, props.queue_->frameNumber());
}

bool OccludedProps::captureHelps(const QueuedRenderContext& context, uint64_t frame) {
    ViewEye& last = eyes_[(std::min)(static_cast<size_t>(context.sceneViewInFrame()), kViews - 1)];
    ViewEye now;
    now.frame = frame;
    occlusion::EyeOf(context.transforms().Top(sa12::Transforms::View).F(), now.at);
    const float distance = std::hypot(now.at[0] - last.at[0], now.at[1] - last.at[1], now.at[2] - last.at[2]);
    const bool stands = last.frame + 1 == frame && distance <= occlusion::Pyramid::StillEyeLimit(now.at);
    last = now;
    // A prop may be asked about before the mark (the 3D skybox's), so this frame's count can have begun.
    const uint32_t asked = adoptedFrame_ == frame ? askedBefore_ : adoptedFrame_ + 1 == frame ? asked_ : 0;
    return stands && asked >= kFewestAsked;
}

void OccludedProps::markCapture(FrameBuffer& buffer, const QueuedRenderContext& context, uint64_t frame) {
    // Source draws a view's world with the identity model matrix, then its brush entities, then the models: the depth up to the
    // first brush entity holds nothing that moves. The first model is the mark when no brush entity came first. A view is marked
    // once per clear of the back buffer's depth; the later of two in a frame (the 3D skybox, then the main view) is handed back.
    if (context.sceneDepthClears() == markedClears_ || !context.worldDrawnInView() || !Sa12OccludedProps() || !context.recordsSceneView()) return;
    markedClears_ = context.sceneDepthClears();
    // Asked in every view: it notes where the eye is.
    if (!captureHelps(context, frame) || software_.replacesCaptures()) {
        ++counts_.unhelpful;
        return;
    }
    ++counts_.marks;
    const sa12::Transforms& transforms = context.transforms();
    auto* mark = buffer.append<CaptureMark>(&runCapture);
    std::memcpy(mark->view, transforms.Top(sa12::Transforms::View).F(), sizeof mark->view);
    std::memcpy(mark->projection, transforms.Top(sa12::Transforms::Projection).F(), sizeof mark->projection);
    mark->frame = frame;
    mark->sceneView = context.sceneViewInFrame();
}

bool OccludedProps::culls() const { return software_.answers() || Sa12OccludedProps(); }

bool OccludedProps::hidden(const QueuedRenderContext& context, uint64_t frame, const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4],
                           bool modelPass) {
    const bool software = SoftwareOcclusion::enabled(), captures = Sa12OccludedProps();
    if (!(software || captures) || !context.recordsSceneView()) return false;
    // The frame's own world first: it holds for a moving eye. The captures are finer and see displacements, so while the eye
    // stands still they may still hide what the grid could not.
    if (software && software_.test(context, boxMin, boxMax, modelToWorld, modelPass) == SoftwareOcclusion::Answer::Hidden) return true;
    if (!captures) return false;
    if (frame != adoptedFrame_) adopt(frame);
    asked_ += modelPass;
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
    askedBefore_ = adoptedFrame_ + 1 == frame ? asked_ : 0;
    adoptedFrame_ = frame;
    asked_ = 0;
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
    case occlusion::Verdict::NoCapture: ++(pyramid_.Valid() ? counts_.tooOld : counts_.noCapture); break;
    case occlusion::Verdict::CameraMoved: counts_.moved++; break;
    case occlusion::Verdict::Edge: counts_.edge++; break;
    case occlusion::Verdict::NearOccluder: counts_.nearOccluder++; break;
    }
}

void OccludedProps::report() {
    const Counts& c = counts_;
    uint64_t refused[2] = {};
    Sa12OccluderRefusals(&refused[0], &refused[1]);
    if (c.tested + c.noCapture + c.tooOld + c.moved + c.edge + c.nearOccluder != 0) {
        Note("occluded props in the last 10 s: %llu tested, %llu culled (%.1f %%); skipped: %llu no capture, %llu too old, %llu camera moved or another view, "
             "%llu at the screen edge or near plane, %llu near occluder; %llu captures, mean age %.1f frames, capture pass %.3f ms GPU; "
             "views: %llu marked, %llu not worth one, %llu after the scene's end, %llu over a script's depth",
             (unsigned long long)c.tested, (unsigned long long)c.culled, c.tested ? 100.0 * double(c.culled) / double(c.tested) : 0.0,
             (unsigned long long)c.noCapture, (unsigned long long)c.tooOld, (unsigned long long)c.moved, (unsigned long long)c.edge, (unsigned long long)c.nearOccluder,
             (unsigned long long)c.captures, c.framesWithCapture ? double(c.ageSum) / double(c.framesWithCapture) : 0.0,
             c.captures ? c.gpuMicroseconds / double(c.captures) / 1000.0 : 0.0, (unsigned long long)c.marks, (unsigned long long)c.unhelpful,
             (unsigned long long)(refused[0] - refusedBefore_[0]), (unsigned long long)(refused[1] - refusedBefore_[1]));
    }
    std::memcpy(refusedBefore_, refused, sizeof refused);
    counts_ = Counts{};
}

}   // namespace g64ms
