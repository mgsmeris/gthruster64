// Occlusion culling with the current frame's own world (shaderapi_software_occlusion, docs/software-occlusion.md), the material
// system's part. On the game thread it notes the solid world triangles each scene view draws; where that view's world ends, worker
// threads make a grid of covered cells from them (render/software_occluders.h), and the boxes of the props and models that follow
// are tested against it. The grid is of the same view and frame as the box, so the eye may move. Where grids hide little, few are made.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>

#include "../core/g64core.h"
#include "../render/software_occluders.h"
#include "queued_context.h"

namespace g64ms {

class Material;

class SoftwareOcclusion final : private WorldTriangleSink {
public:
    enum class Answer { NotReady, Visible, Hidden };

    SoftwareOcclusion() = default;
    // detach() has waited for the workers. Not here: at the end of a process they are gone, and a job they had would never finish.
    ~SoftwareOcclusion() = default;
    SoftwareOcclusion(const SoftwareOcclusion&) = delete;
    SoftwareOcclusion& operator=(const SoftwareOcclusion&) = delete;

    static bool enabled();
    // Whether what the material draws covers what is behind it: a plain world shader with nothing seen through it.
    // Asked for every draw of the world, so the material keeps the answer. Game thread.
    static bool solid(Material& material);
    // The same, found out anew.
    static bool findSolid(Material& material);

    void attach(QueuedRenderContext& context);
    void detach(QueuedRenderContext& context);
    // Whether test() can hide anything in the last view the world was drawn in.
    bool answers() const { return enabled() && (stage_ == Stage::Collecting || stage_ == Stage::Submitted); }
    // Whether the grids of late hid enough to pay for themselves.
    bool pays() const { return enabled() && schedule_.pays(); }
    // The world of the view `context` records is drawn: the workers start on its grid. Later calls for the view do nothing.
    void worldEnds(const QueuedRenderContext& context);
    // Whether the box is hidden in the view `context` records now, which is a scene view. The first question of a view waits for its
    // grid, at most kLongestWait, unless the last waits were in vain (GridSchedule::mayWait). NotReady: no grid (yet), or the view is not the one the grid was made for.
    Answer test(const QueuedRenderContext& context, const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4], bool counted);
    // The tests' view: waits until the grid of the view in progress is finished and its new triangles are known.
    void finishGrid();

private:
    static constexpr std::chrono::microseconds kLongestWait{500};
    static constexpr std::chrono::seconds kReportInterval{10};
    static constexpr size_t kMostIndices = 3 * 60000;       // of a view; what comes later is left out
    static constexpr size_t kMostTrianglesLearnt = 2048;    // after a view, about 5 ms: a new map's would take a worker many frames
    static constexpr size_t kMostVerticesCopied = 32768;    // in a view: once there are as many, further new meshes wait for the next

    enum class Stage { None, Skipped, Collecting, Submitted };      // Skipped: the view gets no grid
    struct ViewKey {
        uint64_t depthClears = 0;
        sa12::M4 view, projection;
    };
    // Threads of the shared scheduler for one grid.
    class CoreRunner final : public occlusion::software::ParallelRunner {
    public:
        int maxThreads() const override;
        void run(int count, void (*task)(void* user, int index, int thread), void* user) override;
    };
    struct Counts {
        uint64_t tested = 0, culled = 0, notReady = 0;
        uint64_t views = 0, late = 0, rested = 0, waited = 0, ranOut = 0, triangles = 0;
        uint64_t waitNanoseconds = 0, gridNanoseconds = 0;
    };

    bool wantsTriangles() const override { return enabled(); }
    void worldTriangles(const QueuedRenderContext& context, const WorldTriangles& triangles) override;
    bool sameView(const QueuedRenderContext& context) const;
    void beginView(const QueuedRenderContext& context);
    void endView();
    static void makeGrid(void* self);
    static void learnTriangles(void* self);
    bool waitForGrid();
    void report();

    // game thread
    Stage stage_ = Stage::None;
    ViewKey key_;
    occlusion::software::OccluderView collecting_;
    occlusion::software::GridSchedule schedule_;
    // of the current view
    bool scheduled_ = false;            // it was to get a grid
    bool waited_ = false;
    bool asked_ = false;                // for its grid, which was not there: at askedAt_
    std::chrono::steady_clock::time_point askedAt_{};
    bool meshesLeftOut_ = false;        // their positions are not copied yet
    size_t verticesCopied_ = 0;
    uint32_t hidden_ = 0;
    double waitedMicroseconds_ = 0.0;

    Counts counts_;
    std::chrono::steady_clock::time_point nextReport_{};

    // the job's from its submission until idle_; grid_ is the game thread's again once ready_
    occlusion::software::OccluderView view_;
    occlusion::software::OccluderRasteriser rasteriser_;
    occlusion::software::OccluderGrid grid_;
    CoreRunner runner_;
    std::atomic<bool> ready_{false}, idle_{true};
    std::chrono::steady_clock::time_point readyAt_{};   // the job's until ready_
    std::atomic<bool> allLearnt_{true};     // after the last view
    std::atomic<uint64_t> gridNanoseconds_{0};
    G64Counter job_{};
};

}   // namespace g64ms
