// Offline test of the asynchronous model build (model_build.h) on the real model corpus:
//   equality   the async build publishes the same hardware data as the synchronous finishModel, and the model has its copy of the .vtx
//   spawn      200 models requested in one frame, workers and residency delayed: every frame's finish work stays within its
//              budget, nothing becomes Ready before its files were read, every model ends Ready
//   cancel     builds cancelled at every point leave no geometry behind
//   holds      a build keeps a reference on every material it has resolved, the published model one per material and loaded LOD; a
//              cancelled build and an unloaded model hold none. Every other part ends without a reference left as well
//   failure    a truncated file fails the build with a reason
//   missing    a model whose materials are all errors reports each missing path once per directory (063100)
//   lifetime   through G64StudioRender001: the counter and the files are unmapped the moment a build is Ready, Failed or cancelled, while
//              the pool's jobs take their time between publishing a result and returning
//   materials  a material that is still being loaded makes the build wait, not the caller
#include "corpus.h"
#include "ext_interface.h"
#include "model_build.h"
#include "sr_fake_geometry.h"
#include "sr_test_compare.h"
#include "sr_test_pool.h"

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <set>
#include <thread>

using namespace sr;
using sr::test::sameHardwareData;
using sr::test::ThreadPool;

namespace {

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
    void retain(void* material) override { inner.retain(material); }
    void release(void* material) override { inner.release(material); }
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
        vtx.open(files.vtx->data(), files.vtx->size(), mdl, &problem);
        FinishResult syncResult;
        const bool built = status == BuildStatus::Ready && prepareModel(mdl, vvd, vtx, BuildOptions{}, &data, &problem) &&
                           finishModel(mdl, std::move(data), materials, syncGeometry, &syncData, &syncResult, &problem);
        if (!built || !sameHardwareData(asyncData, syncData) || result.headerFlagsToSet != syncResult.headerFlagsToSet || hardwareModelOf(&asyncData)->optimizedData != *files.vtx) {
            ++differences;
            if (differences < 5) printf("  %s differs (%s)\n", path.c_str(), error.c_str());
        }
        unloadModel(&asyncData);
        unloadModel(&syncData);
    }
    printf("  %zu differences, %zu finish calls, geometry left %zu\n", differences, finishCalls, asyncGeometry.live());
    check(differences == 0, "async and sync hardware data are equal, and the async model's copy of the .vtx is the file");
    check(asyncGeometry.live() == 0 && asyncGeometry.badReleases == 0, "every geometry released once");
    check(materials.held == 0 && materials.badReleases == 0, "equality: every material reference given back once");
}

// One material resolved per call (no budget left after it), so the build is seen between two of them.
void testMaterialHolds(const std::vector<std::pair<std::string, Files>>& models) {
    constexpr size_t kBuilds = 40;
    ThreadPool pool(2, 0);
    fake::FakeMaterialSource materials;
    fake::FakeGeometryService geometry;
    ModelBuildService service(pool, materials, geometry);
    size_t builds = 0, cancelled = 0, wrongInFlight = 0, wrongCancelled = 0, wrongPublished = 0, wrongUnloaded = 0;
    for (size_t at = 0; at < models.size() && builds < kBuilds; ++at) {
        const Files& files = models[at].second;
        MdlView mdl;
        std::string error;
        if (!mdl.open(files.mdl->data(), files.mdl->size(), &error) || mdl.header().numTextures < 2) continue;
        auto build = service.prepare(inputsOf(files));
        pool.drain();
        StudioHardwareData data{};
        FinishResult result;
        BuildStatus status = service.finish(*build, &data, std::chrono::nanoseconds(0), &result, &error);
        if (status == BuildStatus::Failed) continue;
        wrongInFlight += status != BuildStatus::Pending || materials.held != 1;
        if (builds++ % 2 == 0) {
            service.cancel(*build);
            service.cancel(*build);
            wrongCancelled += materials.held != 0;
            ++cancelled;
            continue;
        }
        while (status == BuildStatus::Pending) {
            status = service.finish(*build, &data, kNoBudget, &result, &error);
            if (status == BuildStatus::Pending) pool.drain();
        }
        if (status != BuildStatus::Ready) {
            wrongPublished += materials.held != 0;
            continue;
        }
        wrongPublished += materials.held != sr::test::materialHoldsOf(data);
        unloadModel(&data);
        wrongUnloaded += materials.held != 0;
    }
    printf("material holds: %zu builds stopped after their first material, %zu of them cancelled; wrong counts: %zu in flight, %zu cancelled, %zu published, %zu unloaded\n", builds,
           cancelled, wrongInFlight, wrongCancelled, wrongPublished, wrongUnloaded);
    check(builds > 4 && wrongInFlight == 0, "a build holds the material it resolved while it waits for the next frame");
    check(wrongCancelled == 0, "a cancelled build holds no material, also when it is cancelled twice");
    check(wrongPublished == 0, "a published model holds one reference per material and loaded LOD, and its build none");
    check(wrongUnloaded == 0 && materials.badReleases == 0, "an unloaded model holds no material, and nothing was released twice");
    check(geometry.live() == 0 && geometry.badReleases == 0, "material holds: geometry released once");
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
    check(materials.inner.held == 0 && materials.inner.badReleases == 0, "spawn: every material reference given back once");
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
    check(materials.inner.held == 0 && materials.inner.badReleases == 0, "cancel leaves no material reference and gives none back twice");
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

// Memory that faults on any access once it is dropped. The addresses are not used again.
class Pages {
public:
    explicit Pages(size_t bytes) : bytes_(bytes), memory_(static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {}
    explicit Pages(const std::vector<uint8_t>& content) : Pages(content.size()) { std::memcpy(memory_, content.data(), content.size()); }
    void drop() { VirtualFree(memory_, bytes_, MEM_DECOMMIT); }
    uint8_t* data() const { return memory_; }
    size_t size() const { return bytes_; }

private:
    size_t bytes_;
    uint8_t* memory_;
};

struct MappedModel {
    explicit MappedModel(const Files& files, bool truncated = false)
        : mdl(*files.mdl), vvd(*files.vvd), vtx(*files.vtx), counter(sizeof(G64Counter)), desc{mdl.data(), mdl.size(), vvd.data(), vvd.size(), vtx.data(), truncated ? vtx.size() / 2 : vtx.size(), 0, "test"} {}
    void drop() {
        for (Pages* pages : {&mdl, &vvd, &vtx, &counter}) pages->drop();
    }
    G64Counter* done() const { return reinterpret_cast<G64Counter*>(counter.data()); }
    Pages mdl, vvd, vtx, counter;
    g64dc::ext::PrepareDesc desc;
};

void testLifetime(const std::vector<std::pair<std::string, Files>>& models) {
    ThreadPool pool(4, 300);
    pool.delayReturns(1500);
    SlowMaterials materials;
    SlowResidency geometry(2);
    ModelBuildService service(pool, materials, geometry);
    StudioRenderExt extension;
    size_t ready = 0, failed = 0, cancelled = 0, early = 0;
    extension.attach(service, kStockHardwareBones, nullptr);
    std::mt19937 random(11);
    for (int round = 0; round < 150; ++round) {
        const bool truncated = round % 3 == 0, cancels = round % 3 == 1;
        MappedModel model(models[static_cast<size_t>(round) % models.size()].second, truncated);
        g64dc::StudioHwDataImage data{};
        g64dc::ext::ModelBuild* build = extension.PrepareModel(model.desc, model.done());
        g64dc::ext::FinishResult result = g64dc::ext::FinishResult::Pending;
        for (int steps = cancels ? static_cast<int>(random() % 12) : INT_MAX; steps > 0 && result == g64dc::ext::FinishResult::Pending; --steps) {
            result = extension.FinishModel(build, &data, 100);
            if (result != g64dc::ext::FinishResult::Pending) early += model.done()->pending != 0;
            else std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
        if (result == g64dc::ext::FinishResult::Pending) {
            extension.CancelModel(build);
            early += model.done()->pending != 0;
            ++cancelled;
        }
        model.drop();
        ready += result == g64dc::ext::FinishResult::Ready;
        failed += result == g64dc::ext::FinishResult::Failed;
        if (result == g64dc::ext::FinishResult::Ready) unloadModel(reinterpret_cast<StudioHardwareData*>(&data));
    }
    // A renderer that disconnects with a build in flight.
    MappedModel last(models.front().second);
    g64dc::StudioHwDataImage data{};
    g64dc::ext::ModelBuild* build = extension.PrepareModel(last.desc, last.done());
    extension.detach();
    early += last.done()->pending != 0;
    last.drop();
    check(extension.FinishModel(build, &data, 100) == g64dc::ext::FinishResult::Failed, "a build whose renderer is gone reports Failed");
    MappedModel refused(models.front().second);
    check(extension.PrepareModel(refused.desc, refused.done()) == nullptr, "a renderer that is not connected takes no build");
    pool.drain();
    printf("lifetime: %zu ready, %zu failed, %zu cancelled, memory unmapped at once; %zu answers while a job was still inside; geometry left %zu\n", ready, failed, cancelled, early,
           geometry.inner.live());
    check(ready > 0 && failed > 0 && cancelled > 0 && early == 0, "no job of a build is left when it ends");
    check(geometry.inner.live() == 0 && geometry.inner.badReleases == 0, "lifetime: geometry released once");
    check(materials.inner.held == 0 && materials.inner.badReleases == 0, "lifetime: every material reference given back once, also by the builds a disconnect ends");
}

void testLoadingMaterials(const std::vector<std::pair<std::string, Files>>& models) {
    ThreadPool pool(4, 0);
    fake::StagedMaterialSource materials;
    fake::FakeGeometryService geometry, plainGeometry;
    ModelBuildService service(pool, materials, geometry);
    StudioRenderExt extension;
    extension.attach(service, kStockHardwareBones, nullptr);
    size_t early = 0, differences = 0, lookups = 0, oneByOne = 0;
    double worstMs = 0;
    for (const auto& [path, files] : models) {
        MappedModel model(files);
        g64dc::StudioHwDataImage data{};
        g64dc::ext::ModelBuild* build = extension.PrepareModel(model.desc, model.done());
        pool.drain();
        materials.forget();
        materials.neverReady = true;
        const auto step = [&](uint64_t ticks) {
            const auto start = std::chrono::steady_clock::now();
            const g64dc::ext::FinishResult result = extension.FinishModel(build, &data, ticks);
            worstMs = std::max(worstMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            return result;
        };
        MdlView mdl;
        std::string problem;
        mdl.open(files.mdl->data(), files.mdl->size(), &problem);
        const bool hasTextures = mdl.header().numTextures > 0;
        for (int i = 0; hasTextures && i < 5; ++i) early += step(i % 2 ? 1000000 : g64dc::ext::kFinishAndWait - 1) != g64dc::ext::FinishResult::Pending;
        std::set<std::string> names;
        for (int t = 0; t < mdl.header().numTextures; ++t) names.insert(mdl.textureName(t));
        oneByOne += !(mdl.header().flags & 0x200) && materials.started() < names.size();   // 0x200: every texture has the one obsolete material
        const size_t before = materials.lookups;
        materials.neverReady = false;
        materials.pollsToLoad = 2;
        g64dc::ext::FinishResult result = g64dc::ext::FinishResult::Pending;
        for (int i = 0; i < 100000 && result == g64dc::ext::FinishResult::Pending; ++i) {
            result = step(1000000);
            if (result == g64dc::ext::FinishResult::Pending) pool.drain();
        }
        lookups += materials.lookups - before;
        // The same materials, waited for.
        VvdView vvd;
        VtxView vtx;
        ModelData plain;
        StudioHardwareData plainData{};
        FinishResult plainResult;
        vvd.open(files.vvd->data(), files.vvd->size(), &problem);
        vtx.open(files.vtx->data(), files.vtx->size(), mdl, &problem);
        const size_t waits = materials.waits, reports = materials.reports.size();
        early += waits != 0;
        materials.reports.clear();
        const bool built = prepareModel(mdl, vvd, vtx, BuildOptions{}, &plain, &problem) && finishModel(mdl, std::move(plain), materials, plainGeometry, &plainData, &plainResult, &problem);
        const auto* header = reinterpret_cast<const MdlHeader*>(model.mdl.data());
        const bool same = built && result == g64dc::ext::FinishResult::Ready && sameHardwareData(*reinterpret_cast<StudioHardwareData*>(&data), plainData) &&
                          header->flags == static_cast<int32_t>(static_cast<uint32_t>(mdl.header().flags) | plainResult.headerFlagsToSet) && reports == materials.reports.size();
        if (!same && ++differences < 5) printf("  %s differs\n", path.c_str());
        materials.reports.clear();
        unloadModel(reinterpret_cast<StudioHardwareData*>(&data));
        unloadModel(&plainData);
    }
    printf("loading materials: %zu models, %zu answers or waits before the materials were there, longest step %.2f ms, %zu lookups, %zu differ from the build that waits\n", models.size(),
           early, worstMs, lookups, differences);
    check(early == 0, "a build whose materials are being loaded stays Pending and waits for none");
    check(oneByOne == 0, "the materials of a model are loaded side by side");
    check(differences == 0, "the model, its header and the complaints are those of a build that waits");
    check(materials.held == 0 && materials.badReleases == 0, "loading materials: every material reference given back once");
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
    testMaterialHolds(models);
    testSpawn(models);
    testCancel(models);
    testFailure(models);
    testMissingMaterials(models);
    testLifetime(models);
    testLoadingMaterials(models);
    printf("%s\n", failures ? "FAILED" : "all async checks hold");
    return failures ? 1 : 0;
}

