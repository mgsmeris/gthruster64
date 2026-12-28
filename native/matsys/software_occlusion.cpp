#include "software_occlusion.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string_view>

#include "../sa12/gpu_passes.h"
#include "diag.h"
#include "material.h"
#include "queued_mesh.h"
#include "vmt.h"

extern "C" const G64Core* G64CoreGet();

namespace g64ms {

namespace {

std::atomic<bool> g_softwareOcclusion{false};    // shaderapi_software_occlusion

using Clock = std::chrono::steady_clock;

uint64_t nanosecondsSince(Clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

bool isSet(Material& material, const char* name, unsigned int& token) {
    IMaterialVar* var = material.FindVarFast(name, &token);
    return var && var->GetIntValueInternal() != 0;
}

}   // namespace

extern "C" void Sa12SetSoftwareOcclusion(bool on) { g_softwareOcclusion = on; }

bool SoftwareOcclusion::enabled() { return g_softwareOcclusion.load(std::memory_order_relaxed); }

bool SoftwareOcclusion::solid(Material& material) {
    if (const std::optional<bool> held = material.heldSolid()) return *held;
    const bool ready = material.drawReady();     // else the question loads the material, which may change its shader half way
    const bool found = findSolid(material);
    if (ready) material.noteSolid(found);
    return found;
}

bool SoftwareOcclusion::findSolid(Material& material) {
    // The shaders the world's brush faces use, which leave their vertices where they are. A material that is not one of them (water,
    // sky, a replacement a script made) covers nothing.
    const std::string_view shader = material.GetShaderName();
    if (!VmtDoc::equalsIgnoreCase(shader, "LightmappedGeneric") && !VmtDoc::equalsIgnoreCase(shader, "WorldVertexTransition_DX9")) return false;
    constexpr uint32_t kSeenThrough = MATERIAL_VAR_NO_DRAW | MATERIAL_VAR_ADDITIVE | MATERIAL_VAR_ALPHATEST | MATERIAL_VAR_ZNEARER | MATERIAL_VAR_IGNOREZ |
                                      MATERIAL_VAR_DECAL | MATERIAL_VAR_TRANSLUCENT | MATERIAL_VAR_WIREFRAME;
    if (material.GetMaterialVarFlag(kSeenThrough) || material.IsTranslucent() || material.IsAlphaTested() || material.GetAlphaModulation() < 1.0f) return false;
    // The shader files hold no pixel shader for these two without a second texture and a cube map: such a material draws nothing.
    static unsigned int noEnvmap = 0, noEnvmap2 = 0;
    return !isSet(material, "$basetexturenoenvmap", noEnvmap) && !isSet(material, "$basetexture2noenvmap", noEnvmap2);
}

void SoftwareOcclusion::attach(QueuedRenderContext& context) {
    context.setWorldTriangleSink(this);
    schedule_ = {};
}

void SoftwareOcclusion::detach(QueuedRenderContext& context) {
    context.setWorldTriangleSink(nullptr);
    if (const G64Core* core = G64CoreGet()) core->Wait(&job_, G64_FRAME);
    stage_ = Stage::None;
    scheduled_ = false;
}

bool SoftwareOcclusion::sameView(const QueuedRenderContext& context) const {
    const sa12::Transforms& transforms = context.transforms();
    return stage_ != Stage::None && key_.depthClears == context.depthClears() &&
           std::memcmp(key_.view.F(), transforms.Top(sa12::Transforms::View).F(), sizeof(float) * 16) == 0 &&
           std::memcmp(key_.projection.F(), transforms.Top(sa12::Transforms::Projection).F(), sizeof(float) * 16) == 0;
}

void SoftwareOcclusion::beginView(const QueuedRenderContext& context) {
    endView();
    const sa12::Transforms& transforms = context.transforms();
    key_ = {context.depthClears(), transforms.Top(sa12::Transforms::View), transforms.Top(sa12::Transforms::Projection)};
    stage_ = Stage::Skipped;
    // The 3D skybox has few models, and its job could still run when the main view needs the workers.
    const sa12::M4& projection = key_.projection;
    if (sa12::IsSkyboxProjection(projection.m[2][2], projection.m[3][2], projection.m[2][3])) return;
    const Clock::time_point now = Clock::now();
    if (now >= nextReport_) report();
    scheduled_ = schedule_.beginView(now);
    if (!scheduled_) {
        counts_.rested++;
        return;
    }
    waited_ = asked_ = meshesLeftOut_ = false;
    verticesCopied_ = 0;
    hidden_ = 0;
    waitedMicroseconds_ = 0.0;
    collecting_.draws.clear();
    collecting_.indices.clear();
    context.backBufferSize(collecting_.width, collecting_.height);
    if (collecting_.setMatrices(key_.view.F(), key_.projection.F())) stage_ = Stage::Collecting;
}

void SoftwareOcclusion::endView() {
    if (!scheduled_) return;
    scheduled_ = false;
    if (asked_ && !waited_) schedule_.viewWithoutWait(ready_.load(std::memory_order_acquire) && readyAt_ - askedAt_ < kLongestWait);
    schedule_.endView(hidden_, waitedMicroseconds_, !meshesLeftOut_ && allLearnt_.load(std::memory_order_relaxed), Clock::now());
}

void SoftwareOcclusion::worldTriangles(const QueuedRenderContext& context, const WorldTriangles& triangles) {
    if (!sameView(context)) beginView(context);
    if (stage_ != Stage::Collecting || !solid(triangles.material)) return;     // once the grid is being made, what is drawn is not in it
    const auto count = static_cast<size_t>(triangles.indexCount);
    if (collecting_.indices.size() + count > kMostIndices) return;
    const bool copies = !triangles.vertices.hasPositions();
    if (copies && verticesCopied_ >= kMostVerticesCopied) {
        meshesLeftOut_ = true;
        return;
    }
    std::shared_ptr<const occlusion::software::MeshPositions> positions = triangles.vertices.positions();
    if (!positions) return;
    if (copies) verticesCopied_ += positions->points.size();
    const auto first = static_cast<uint32_t>(collecting_.indices.size());
    collecting_.indices.insert(collecting_.indices.end(), triangles.indices, triangles.indices + count);
    collecting_.draws.push_back({std::move(positions), first, static_cast<uint32_t>(count)});
}

void SoftwareOcclusion::worldEnds(const QueuedRenderContext& context) {
    if (stage_ != Stage::Collecting || collecting_.draws.empty() || !context.recordsSceneView() || !sameView(context)) return;
    const G64Core* core = G64CoreGet();
    if (!core || !idle_.load(std::memory_order_acquire)) {
        // The last view's job has not ended: this view has no grid.
        counts_.late++;
        stage_ = Stage::Skipped;
        return;
    }
    stage_ = Stage::Submitted;
    counts_.views++;
    counts_.triangles += collecting_.indices.size() / 3;
    counts_.gridNanoseconds += gridNanoseconds_.exchange(0, std::memory_order_relaxed);
    std::swap(view_, collecting_);
    ready_.store(false, std::memory_order_relaxed);
    idle_.store(false, std::memory_order_relaxed);
    core->Submit(&makeGrid, this, G64_FRAME, &job_);
}

void SoftwareOcclusion::makeGrid(void* self) {
    auto& occlusion = *static_cast<SoftwareOcclusion*>(self);
    const Clock::time_point start = Clock::now();
    occlusion.rasteriser_.rasterise(occlusion.view_, occlusion.runner_, occlusion.grid_);
    occlusion.gridNanoseconds_.store(nanosecondsSince(start), std::memory_order_relaxed);
    occlusion.readyAt_ = Clock::now();
    occlusion.ready_.store(true, std::memory_order_release);
    occlusion.view_.draws.clear();      // the meshes may go
    if (!occlusion.rasteriser_.hasUnknown()) {
        occlusion.allLearnt_.store(true, std::memory_order_relaxed);
        occlusion.idle_.store(true, std::memory_order_release);
        return;
    }
    // A job of its own, and not a frame's: the game thread runs those itself while it waits for one.
    occlusion.allLearnt_.store(false, std::memory_order_relaxed);
    G64CoreGet()->Submit(&learnTriangles, self, G64_LOAD, &occlusion.job_);
}

void SoftwareOcclusion::learnTriangles(void* self) {
    auto& occlusion = *static_cast<SoftwareOcclusion*>(self);
    occlusion.allLearnt_.store(occlusion.rasteriser_.learn(kMostTrianglesLearnt), std::memory_order_relaxed);
    occlusion.idle_.store(true, std::memory_order_release);
}

SoftwareOcclusion::Answer SoftwareOcclusion::test(const QueuedRenderContext& context, const float boxMin[3], const float boxMax[3],
                                                  const float modelToWorld[3][4], bool counted) {
    worldEnds(context);     // a view without brush entities ends its world at its first model
    if (stage_ != Stage::Submitted || !sameView(context) || !waitForGrid()) {
        counts_.notReady += counted;
        return Answer::NotReady;
    }
    const bool hidden = grid_.hides(boxMin, boxMax, modelToWorld);
    if (counted) {
        counts_.tested++;
        counts_.culled += hidden;
        hidden_ += hidden;
    }
    return hidden ? Answer::Hidden : Answer::Visible;
}

bool SoftwareOcclusion::waitForGrid() {
    if (ready_.load(std::memory_order_acquire)) return true;
    if (asked_) return false;
    asked_ = true;
    askedAt_ = Clock::now();
    if (!schedule_.mayWait()) return false;
    waited_ = true;
    counts_.waited++;
    bool ready = false;
    while (!ready && Clock::now() - askedAt_ < kLongestWait) {
        _mm_pause();
        ready = ready_.load(std::memory_order_acquire);
    }
    const uint64_t nanoseconds = nanosecondsSince(askedAt_);
    counts_.waitNanoseconds += nanoseconds;
    waitedMicroseconds_ = static_cast<double>(nanoseconds) / 1e3;
    counts_.ranOut += !ready;
    schedule_.waitEnded(ready);
    return ready;
}

void SoftwareOcclusion::finishGrid() {
    if (const G64Core* core = G64CoreGet()) core->Wait(&job_, G64_FRAME);
}

void SoftwareOcclusion::report() {
    const Counts& c = counts_;
    if (nextReport_ != Clock::time_point{} && c.views + c.rested + c.late != 0) {
        const auto perView = [&](uint64_t sum) { return c.views ? static_cast<double>(sum) / static_cast<double>(c.views) : 0.0; };
        Note("software occlusion in the last 10 s: %llu tested, %llu hidden (%.1f %%), %llu without a grid; %llu views with %.0f world triangles, "
             "grid %.3f ms, game thread waited %.3f ms a view (%llu waits, %llu ran out); "
             "%llu views late, %llu left without one as grids hid too little",
             static_cast<unsigned long long>(c.tested), static_cast<unsigned long long>(c.culled),
             c.tested ? 100.0 * static_cast<double>(c.culled) / static_cast<double>(c.tested) : 0.0, static_cast<unsigned long long>(c.notReady),
             static_cast<unsigned long long>(c.views), perView(c.triangles), perView(c.gridNanoseconds) / 1e6, perView(c.waitNanoseconds) / 1e6,
             static_cast<unsigned long long>(c.waited), static_cast<unsigned long long>(c.ranOut), static_cast<unsigned long long>(c.late),
             static_cast<unsigned long long>(c.rested));
    }
    counts_ = Counts{};
    nextReport_ = Clock::now() + kReportInterval;
}

// ---- the workers

int SoftwareOcclusion::CoreRunner::maxThreads() const {
    constexpr int kMostThreads = 6;
    return std::clamp(G64CoreGet()->Workers(), 1, kMostThreads);
}

void SoftwareOcclusion::CoreRunner::run(int count, void (*task)(void* user, int index, int thread), void* user) {
    struct Shared {
        void (*task)(void*, int, int);
        void* user;
        int count;
        std::atomic<int> next{0}, threads{0};

        static void work(void* self) {
            auto& shared = *static_cast<Shared*>(self);
            const int thread = shared.threads.fetch_add(1, std::memory_order_relaxed);
            for (int i = shared.next.fetch_add(1, std::memory_order_relaxed); i < shared.count; i = shared.next.fetch_add(1, std::memory_order_relaxed))
                shared.task(shared.user, i, thread);
        }
    } shared{task, user, count};
    const G64Core* core = G64CoreGet();
    G64Counter helpers{};
    const int threads = (std::min)(maxThreads(), count);
    for (int i = 1; i < threads; ++i) core->Submit(&Shared::work, &shared, G64_FRAME, &helpers);
    Shared::work(&shared);
    core->Wait(&helpers, G64_FRAME);
}

}   // namespace g64ms
