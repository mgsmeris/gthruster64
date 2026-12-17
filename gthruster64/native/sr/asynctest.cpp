// Offline test of the asynchronous model build (model_build.h) on the real model corpus:
//   equality   the async build publishes the same hardware data as the synchronous finishModel
//   spawn      200 models requested in one frame, workers and residency delayed: every frame's finish work stays within its
//              budget, nothing becomes Ready before its files were read, every model ends Ready
//   cancel     builds cancelled at every point leave no geometry behind
//   failure    a truncated file fails the build with a reason
//   missing    a model whose materials are all errors reports each missing path once per directory (063100)
#include "corpus.h"
#include "model_build.h"
#include "sr_fake_geometry.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <thread>

using namespace sr;

namespace {

class ThreadPool final : public JobSystem {
public:
    explicit ThreadPool(unsigned threads, unsigned maxDelayMicroseconds) : maxDelay_(maxDelayMicroseconds) {
        for (unsigned i = 0; i < threads; ++i) workers_.emplace_back([this, i] { run(i); });
    }
    ~ThreadPool() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        for (std::thread& worker : workers_) worker.join();
    }
    void submit(std::function<void()> job) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(job));
            ++pending_;
        }
        wake_.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this] { return pending_ == 0; });
    }

private:
    void run(unsigned seed) {
        std::mt19937 random(seed + 1);
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            if (maxDelay_) std::this_thread::sleep_for(std::chrono::microseconds(random() % maxDelay_));
            job();
            std::lock_guard<std::mutex> lock(mutex_);
            if (--pending_ == 0) idle_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<std::function<void()>> queue_;
    size_t pending_ = 0;
    bool stopping_ = false;
    unsigned maxDelay_;
    std::vector<std::thread> workers_;
};

// A geometry is resident only after it has been asked about a few times, as an upload queue would make it.
class SlowResidency final : public GeometryService {
public:
    explicit SlowResidency(unsigned maxPolls) : maxPolls_(maxPolls) {}
    GeometryHandle createGeometry(const GeometryDesc& desc, std::vector<uint8_t>&& blob) override { return inner.createGeometry(desc, std::move(blob)); }
    bool isResident(GeometryHandle handle) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        int& left = pollsLeft_.try_emplace(handle, static_cast<int>(handle % (maxPolls_ + 1))).first->second;
        return left-- <= 0;
    }
    void releaseGeometry(GeometryHandle handle) override { inner.releaseGeometry(handle); }

    fake::FakeGeometryService inner;

private:
    unsigned maxPolls_;
    mutable std::mutex mutex_;
    mutable std::map<GeometryHandle, int> pollsLeft_;
};

// The fake materials, each lookup taking a little time as a real material file lookup does.
class SlowMaterials final : public MaterialSource {
public:
    MaterialInfo findMaterial(const char* path) override {
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(40);
        while (std::chrono::steady_clock::now() < until) {}
        return inner.findMaterial(path);
    }
    void reportMissing(const char* path, const char* prefix) override { inner.reportMissing(path, prefix); }
    fake::FakeMaterialSource inner;
};

class ErrorMaterials final : public MaterialSource {
public:
    MaterialInfo findMaterial(const char*) override {
        MaterialInfo info;
        info.isError = true;
        info.material = &marker;
        return info;
    }
    void reportMissing(const char* path, const char* prefix) override { reports.push_back(std::string(prefix) + path); }
    int marker = 0;
    std::vector<std::string> reports;
};

struct Files {
    std::shared_ptr<std::vector<uint8_t>> mdl, vvd, vtx;
};

bool loadFiles(const PackLibrary& library, const std::string& path, Files* out) {
    ModelFiles files;
    if (!library.loadModel(path, files) || files.vtx.empty() || files.vvd.empty()) return false;
    out->mdl = std::make_shared<std::vector<uint8_t>>(std::move(files.mdl));
    out->vvd = std::make_shared<std::vector<uint8_t>>(std::move(files.vvd));
    out->vtx = std::make_shared<std::vector<uint8_t>>(std::move(files.vtx));
    return true;
}

PrepareInputs inputsOf(const Files& files) {
    PrepareInputs inputs;
    inputs.mdl = std::shared_ptr<const void>(files.mdl, files.mdl->data());   // aliasing: shares the vector, points at its bytes
    inputs.vvd = std::shared_ptr<const void>(files.vvd, files.vvd->data());
    inputs.vtx = std::shared_ptr<const void>(files.vtx, files.vtx->data());
    inputs.mdlSize = files.mdl->size();
    inputs.vvdSize = files.vvd->size();
    inputs.vtxSize = files.vtx->size();
    return inputs;
}

int failures = 0;

void check(bool ok, const char* what, const std::string& detail = std::string()) {
    if (ok) return;
    ++failures;
    printf("  FAIL %s %s\n", what, detail.c_str());
}

std::vector<std::pair<std::string, Files>> pickModels(const PackLibrary& library, const std::vector<std::string>& paths, size_t count) {
    std::vector<std::pair<std::string, Files>> picked;
    for (size_t i = 0; i < paths.size() && picked.size() < count; i += std::max<size_t>(1, paths.size() / (count * 2))) {
        Files files;
        if (loadFiles(library, paths[i], &files)) picked.emplace_back(paths[i], std::move(files));
    }
    return picked;
}

bool sameHardwareData(StudioHardwareData& a, StudioHardwareData& b) {
    if (a.rootLod != b.rootLod || a.numLods != b.numLods || a.numStudioMeshes != b.numStudioMeshes) return false;
    HardwareModel* left = hardwareModelOf(&a);
    HardwareModel* right = hardwareModelOf(&b);
    for (int l = a.rootLod; l < a.numLods; ++l) {
        const LodGeometry& x = left->lodGeometry[static_cast<size_t>(l)];
        const LodGeometry& y = right->lodGeometry[static_cast<size_t>(l)];
        if (x.geometries.size() != y.geometries.size() || x.groups.size() != y.groups.size() || x.ranges.size() != y.ranges.size() ||
            x.flexDeltas.size() != y.flexDeltas.size() || x.decalBoneRemap != y.decalBoneRemap)
            return false;
        for (size_t r = 0; r < x.ranges.size(); ++r)
            if (x.ranges[r].baseVertex != y.ranges[r].baseVertex || x.ranges[r].firstIndex != y.ranges[r].firstIndex || x.ranges[r].indexCount != y.ranges[r].indexCount) return false;
        if (a.lods[l].switchPoint != b.lods[l].switchPoint || a.lods[l].numMaterials != b.lods[l].numMaterials) return false;
        for (int t = 0; t < a.lods[l].numMaterials; ++t)
            if (a.lods[l].materials[t] != b.lods[l].materials[t] || a.lods[l].materialFlags[t] != b.lods[l].materialFlags[t]) return false;
    }
    return left->eyes.size() == right->eyes.size();
}

void testEquality(const std::vector<std::pair<std::string, Files>>& models) {
    printf("equality with the synchronous build: %zu models\n", models.size());
    ThreadPool pool(4, 0);
    fake::FakeMaterialSource materials;
    fake::FakeGeometryService asyncGeometry, syncGeometry;
    ModelBuildService service(pool, materials, asyncGeometry);
    size_t differences = 0, finishCalls = 0;
    for (const auto& [path, files] : models) {
        auto build = service.prepare(inputsOf(files));
        StudioHardwareData asyncData{}, syncData{};
        FinishResult result;
        std::string error;
        BuildStatus status = BuildStatus::Pending;
        while (status == BuildStatus::Pending) {
            status = service.finish(*build, &asyncData, std::chrono::microseconds(50), &result, &error);
            ++finishCalls;
            std::this_thread::yield();
        }
        MdlView mdl;
        VvdView vvd;
        VtxView vtx;
        ModelData data;
        std::string problem;
        mdl.open(files.mdl->data(), files.mdl->size(), &problem);
        vvd.open(files.vvd->data(), files.vvd->size(), &problem);
        vtx.open(files.vtx->data(), files.vtx->size(), &problem);
        FinishResult syncResult;
        const bool built = status == BuildStatus::Ready && prepareModel(mdl, vvd, vtx, BuildOptions{}, &data, &problem) &&
                           finishModel(mdl, std::move(data), materials, syncGeometry, &syncData, &syncResult, &problem);
        if (!built || !sameHardwareData(asyncData, syncData) || result.headerFlagsToSet != syncResult.headerFlagsToSet) {
            ++differences;
            if (differences < 5) printf("  %s differs (%s)\n", path.c_str(), error.c_str());
        }
        unloadModel(&asyncData);
        unloadModel(&syncData);
    }
    printf("  %zu differences, %zu finish calls, geometry left %zu\n", differences, finishCalls, asyncGeometry.live());
    check(differences == 0, "async and sync hardware data are equal");
    check(asyncGeometry.live() == 0 && asyncGeometry.badReleases == 0, "every geometry released once");
}

void testSpawn(const std::vector<std::pair<std::string, Files>>& models) {
    constexpr size_t kRequests = 200;
    constexpr auto kFrameBudget = std::chrono::milliseconds(2);
    ThreadPool pool(4, 2000);
    SlowMaterials materials;
    SlowResidency geometry(3);
    ModelBuildService service(pool, materials, geometry);

    struct Request {
        std::shared_ptr<ModelBuild> build;
        StudioHardwareData data{};
        FinishResult result;
        int readyFrame = -1, preparedFrame = -1;
        bool ready = false;
    };
    std::vector<Request> requests(kRequests);
    for (size_t i = 0; i < kRequests; ++i) {
        auto files = models[i % models.size()].second;
        requests[i].build = service.prepare(inputsOf(files));
    }

    double worstFrameMs = 0;
    size_t readyBeforePrepared = 0, remaining = kRequests;
    int frame = 0;
    for (; remaining > 0 && frame < 5000; ++frame) {
        const auto frameStart = std::chrono::steady_clock::now();
        for (Request& request : requests) {
            if (request.ready) continue;
            if (request.preparedFrame < 0 && request.build->prepared()) request.preparedFrame = frame;
            const auto spent = std::chrono::steady_clock::now() - frameStart;
            if (spent >= kFrameBudget) break;
            std::string error;
            const BuildStatus status = service.finish(*request.build, &request.data, kFrameBudget - spent, &request.result, &error);
            if (status == BuildStatus::Failed) {
                check(false, "a spawn model failed", error);
                request.ready = true;
                --remaining;
            } else if (status == BuildStatus::Ready) {
                if (request.preparedFrame < 0) ++readyBeforePrepared;
                request.ready = true;
                request.readyFrame = frame;
                --remaining;
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameStart).count();
        worstFrameMs = std::max(worstFrameMs, ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));   // the rest of the frame
    }
    int lastReady = 0;
    for (const Request& request : requests) lastReady = std::max(lastReady, request.readyFrame);
    printf("spawn scene: %zu models, all ready after %d frames, worst finish work in a frame %.2f ms (budget %lld ms)\n", kRequests, lastReady + 1, worstFrameMs,
           static_cast<long long>(kFrameBudget.count()));
    check(remaining == 0, "every spawn model becomes ready", std::to_string(remaining) + " left");
    check(readyBeforePrepared == 0, "no model is ready before its files were read");
    check(worstFrameMs < 50.0, "no frame over 50 ms", std::to_string(worstFrameMs));
    check(worstFrameMs < 2.0 + 1.0, "a frame stays within its budget plus one material", std::to_string(worstFrameMs));
    for (Request& request : requests) unloadModel(&request.data);
    pool.drain();
    check(geometry.inner.live() == 0 && geometry.inner.badReleases == 0, "spawn: geometry released once");
}

void testCancel(const std::vector<std::pair<std::string, Files>>& models) {
    ThreadPool pool(4, 800);
    SlowMaterials materials;
    SlowResidency geometry(2);
    ModelBuildService service(pool, materials, geometry);
    std::mt19937 random(7);
    size_t cancelled = 0, finished = 0;
    for (int round = 0; round < 60; ++round) {
        auto build = service.prepare(inputsOf(models[static_cast<size_t>(round) % models.size()].second));
        StudioHardwareData data{};
        FinishResult result;
        std::string error;
        const int steps = static_cast<int>(random() % 6);
        BuildStatus status = BuildStatus::Pending;
        for (int i = 0; i < steps && status == BuildStatus::Pending; ++i) {
            status = service.finish(*build, &data, std::chrono::microseconds(30), &result, &error);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (status == BuildStatus::Ready) {
            unloadModel(&data);
            ++finished;
        } else {
            service.cancel(*build);
            ++cancelled;
            check(service.finish(*build, &data, std::chrono::microseconds(30), &result, &error) == BuildStatus::Failed, "a cancelled build reports Failed");
        }
    }
    pool.drain();
    printf("cancel: %zu cancelled at random points, %zu finished first, geometry left %zu\n", cancelled, finished, geometry.inner.live());
    check(geometry.inner.live() == 0 && geometry.inner.badReleases == 0, "cancel leaves no geometry and releases nothing twice");
}

void testFailure(const std::vector<std::pair<std::string, Files>>& models) {
    ThreadPool pool(2, 0);
    SlowMaterials materials;
    fake::FakeGeometryService geometry;
    ModelBuildService service(pool, materials, geometry);
    Files broken = models.front().second;
    broken.vtx = std::make_shared<std::vector<uint8_t>>(broken.vtx->begin(), broken.vtx->begin() + static_cast<std::ptrdiff_t>(broken.vtx->size() / 2));
    auto build = service.prepare(inputsOf(broken));
    pool.drain();
    StudioHardwareData data{};
    FinishResult result;
    std::string error;
    const BuildStatus status = service.finish(*build, &data, std::chrono::milliseconds(1), &result, &error);
    printf("failure: truncated .vtx -> %s (%s)\n", status == BuildStatus::Failed ? "Failed" : "not failed", error.c_str());
    check(status == BuildStatus::Failed && !error.empty(), "a truncated file fails the build with a reason");
    check(geometry.live() == 0, "a failed build leaves no geometry");
}

void testMissingMaterials(const std::vector<std::pair<std::string, Files>>& models) {
    ThreadPool pool(2, 0);
    ErrorMaterials materials;
    fake::FakeGeometryService geometry;
    ModelBuildService service(pool, materials, geometry);
    const Files& files = models.front().second;
    auto build = service.prepare(inputsOf(files));
    pool.drain();
    StudioHardwareData data{};
    FinishResult result;
    std::string error;
    BuildStatus status = BuildStatus::Pending;
    while (status == BuildStatus::Pending) status = service.finish(*build, &data, std::chrono::milliseconds(5), &result, &error);
    MdlView mdl;
    mdl.open(files.mdl->data(), files.mdl->size(), &error);
    const size_t expected = static_cast<size_t>(mdl.header().numTextures) * static_cast<size_t>(mdl.header().numCdTextures);
    printf("missing materials: %s, %zu textures x %zu directories -> %zu reports", models.front().first.c_str(), static_cast<size_t>(mdl.header().numTextures),
           static_cast<size_t>(mdl.header().numCdTextures), materials.reports.size());
    if (!materials.reports.empty()) printf(" (first: \"%s\")", materials.reports.front().c_str());
    printf("\n");
    check(status == BuildStatus::Ready, "a model with only error materials still builds");
    check((mdl.header().flags & 0x200) || materials.reports.size() == expected, "one report per texture and directory");
    check(materials.reports.empty() || materials.reports.front().find(" : ") != std::string::npos, "the report carries the model name and \" : \"");
    unloadModel(&data);
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];

    PackLibrary library;
    const size_t mounted = library.mount(defaultPacks(gameDirectory));
    const std::vector<std::string> paths = library.modelPaths();
    if (mounted == 0 || paths.empty()) {
        printf("FAIL no packs or models: the game is not installed here\n");
        return 1;
    }
    const auto models = pickModels(library, paths, 120);
    printf("%zu models picked from %zu\n", models.size(), paths.size());
    if (models.empty()) return 1;

    testEquality(models);
    testSpawn(models);
    testCancel(models);
    testFailure(models);
    testMissingMaterials(models);
    printf("%s\n", failures ? "FAILED" : "all async checks hold");
    return failures ? 1 : 0;
}

