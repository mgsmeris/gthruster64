// The asynchronous model build (docs/studiorender-rewrite.md 4.3): the stock LoadModel split into a part that needs no
// front object and runs on workers, and a part that talks to the material system and runs on the game thread in small steps.
//
//   prepare()  any thread  reads the three files and builds ModelData (a G64_LOAD job); the files stay alive through the
//                          shared pointers the build holds, so the caller can drop its own at once
//   finish()   game thread resolves materials a few at a time within a time budget, queues the geometry jobs, and when
//                          every geometry reports resident publishes the studiohwdata_t; returns Pending until then
//   cancel()   game thread drops a build whose model was flushed; in-flight jobs release what they made
//
// While a build is Pending the caller (B2) answers GetHardwareData with null and the engine skips the model; nothing is
// drawn in its place.
#pragma once
#include "model_finish.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

namespace sr {

// Where background work runs. The real one is g64core's G64_LOAD class; tests use a thread pool.
class JobSystem {
public:
    virtual ~JobSystem() = default;
    virtual void submit(std::function<void()> job) = 0;
};

// The three model files, shared with whoever read them. The memory must stay valid and unchanged while any reference exists.
struct PrepareInputs {
    std::shared_ptr<const void> mdl, vvd, vtx;
    size_t mdlSize = 0, vvdSize = 0, vtxSize = 0;
    BuildOptions options;
};

enum class BuildStatus { Pending, Ready, Failed };

class ModelBuild;

class ModelBuildService {
public:
    ModelBuildService(JobSystem& jobs, MaterialSource& materials, GeometryService& geometry) : jobs_(jobs), materials_(materials), geometry_(geometry) {}

    std::shared_ptr<ModelBuild> prepare(const PrepareInputs& inputs);

    // Advances `build` for at most about `budget` (one material is always resolved, so a call makes progress). On Ready,
    // `hardwareData` and `*result` are filled and the build holds nothing more; on Failed `*error` says why.
    BuildStatus finish(ModelBuild& build, StudioHardwareData* hardwareData, std::chrono::nanoseconds budget, FinishResult* result, std::string* error);

    void cancel(ModelBuild& build);

private:
    void submitGeometryJobs(const std::shared_ptr<ModelBuild>& build);

    JobSystem& jobs_;
    MaterialSource& materials_;
    GeometryService& geometry_;
};

class ModelBuild : public std::enable_shared_from_this<ModelBuild> {
public:
    // True once the worker finished reading the files (successfully or not); finish() has something to do from then on.
    bool prepared() const { return stage_.load(std::memory_order_acquire) >= Stage::Prepared; }
    // Whether the .vtx has the short strip groups; known once prepared.
    bool shortVtxLayout() const { return vtx_.shortLayout(); }

private:
    friend class ModelBuildService;
    enum class Stage { Preparing, Prepared, PreparingFailed, Materials, Geometry, Done, Cancelled };

    PrepareInputs inputs_;
    std::atomic<Stage> stage_{Stage::Preparing};
    std::string error_;

    // Written by the worker before the release store of stage_, read by the game thread after the acquire load.
    MdlView mdl_;
    VvdView vvd_;
    VtxView vtx_;
    ModelData data_;

    // Game thread only.
    std::vector<MaterialInfo> infos_;
    uint32_t headerFlags_ = 0;
    int nextTexture_ = 0;
    std::vector<GeometryJob> geometryJobs_;
    bool geometrySubmitted_ = false;

    // Written by geometry jobs; `mutex_` orders them against cancel().
    std::mutex mutex_;
    std::vector<GeometryOutput> outputs_;
    bool cancelled_ = false;
    std::atomic<size_t> jobsDone_{0};
};

}   // namespace sr
