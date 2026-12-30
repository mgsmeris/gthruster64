// The asynchronous model build (docs/studiorender-rewrite.md 4.3): the stock LoadModel split into a part that needs no
// front object and runs on workers, and a part that talks to the material system and runs on the game thread in small steps.
//
//   prepare()  any thread  reads the three files, builds ModelData and copies the .vtx for the model to keep (a G64_LOAD job);
//                          the files stay alive through the shared pointers the build holds, so the caller can drop its own at once
//   finish()   game thread resolves materials a few at a time within a time budget, queues the geometry jobs, and when
//                          every geometry reports resident publishes the studiohwdata_t; returns Pending until then, also while a
//                          material it needs is still being loaded
//   cancel()   game thread drops a build whose model was flushed; in-flight jobs release what they made
//
// While a build is Pending the caller (B2) answers GetHardwareData with null and the engine skips the model; nothing is
// drawn in its place.
#pragma once
#include "model_finish.h"
#include "../core/g64core.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

namespace sr {

// Where background work runs. The real one is the scheduler of g64core; tests use a thread pool.
class JobSystem {
public:
    virtual ~JobSystem() = default;
    // `done`, when given, counts the job until it has returned. Whoever sees it at zero may free it.
    virtual void submit(std::function<void()> job, G64Priority priority = G64_LOAD, G64Counter* done = nullptr) = 0;
    // Returns when `done` is at zero; meanwhile the caller runs jobs of the class `help` or a more urgent one.
    virtual void wait(G64Counter& done, G64Priority help) = 0;
};

// The three model files, shared with whoever read them. The memory must stay valid and unchanged while any reference exists.
struct PrepareInputs {
    std::shared_ptr<const void> mdl, vvd, vtx;
    size_t mdlSize = 0, vvdSize = 0, vtxSize = 0;
    BuildOptions options;
};

enum class BuildStatus { Pending, Ready, Failed };

class ModelBuild;

// For finish(): the call waits for the loads of the materials instead of answering Pending for them.
constexpr std::chrono::nanoseconds kNoBudget = std::chrono::nanoseconds::max();

class ModelBuildService {
public:
    ModelBuildService(JobSystem& jobs, MaterialSource& materials, GeometryService& geometry) : jobs_(jobs), materials_(materials), geometry_(geometry) {}

    // Every job of the build runs in the class `priority` and is counted in `done`, when given. finish() then answers Ready or Failed
    // only once they have all returned, so the caller may free the counter and the files.
    std::shared_ptr<ModelBuild> prepare(const PrepareInputs& inputs, G64Priority priority = G64_LOAD, G64Counter* done = nullptr);

    // Advances `build` for at most about `budget` (one material that is loaded is always resolved, so a call makes progress). On
    // Ready, `hardwareData` and `*result` are filled, the model has its copy of the .vtx and the build holds nothing more; on Failed
    // `*error` says why.
    BuildStatus finish(ModelBuild& build, StudioHardwareData* hardwareData, std::chrono::nanoseconds budget, FinishResult* result, std::string* error);

    // With a counter given to prepare() no job of the build runs any more when this returns.
    void cancel(ModelBuild& build);

private:
    void submitGeometryJobs(const std::shared_ptr<ModelBuild>& build);
    bool resolveNextMaterial(ModelBuild& build, bool wait);
    void releaseMaterials(ModelBuild& build);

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

    bool jobsRunning() const { return done_ && *const_cast<const volatile long*>(&done_->pending) != 0; }

    PrepareInputs inputs_;
    G64Priority priority_ = G64_LOAD;
    G64Counter* done_ = nullptr;
    std::atomic<bool> dropped_{false};   // cancel() was called: a job that has not started does nothing
    std::atomic<Stage> stage_{Stage::Preparing};
    std::string error_;

    // Written by the worker before the release store of stage_, read by the game thread after the acquire load.
    MdlView mdl_;
    VvdView vvd_;
    VtxView vtx_;
    ModelData data_;
    std::vector<uint8_t> optimizedData_;   // the copy of the .vtx the model keeps (HardwareModel::optimizedData), which finish() only moves

    // Game thread only.
    // One per texture, filled as the textures are resolved. The build spans frames, so it holds a reference on every material in here
    // until the model has its own or the build ends without one; the list is empty from then on.
    std::vector<MaterialInfo> infos_;
    uint32_t headerFlags_ = 0;
    int nextTexture_ = 0;
    int nextRequest_ = 0;                // the textures before it were resolved or had their material asked for
    TextureSearch search_;               // of texture nextTexture_, kept while a material of it is being loaded
    std::vector<GeometryJob> geometryJobs_;
    bool geometrySubmitted_ = false;

    // Written by geometry jobs; `mutex_` orders them against cancel().
    std::mutex mutex_;
    std::vector<GeometryOutput> outputs_;
    bool cancelled_ = false;
    std::atomic<size_t> jobsDone_{0};
};

}   // namespace sr
