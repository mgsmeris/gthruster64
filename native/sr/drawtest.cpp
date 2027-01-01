// Offline test of the draw path (lod.h, context_block.h, draw_request.h) against the fake command stream, on real models:
//   overrides   the truth table of slots 33, 47, 48 and 49 and the material pick
//   lod         computeModelLod against a second reading of the switch points
//   selection   the meshes a body and skin draw equal a second reading of the .mdl
//   modes       inline recording and parallel recording (batch sizes 1, 7, 16, delayed and out-of-step workers) execute
//               the same operations, also when the caller overwrites its arguments and the context right after each call
//   unload      models unloaded while drawn are never freed before the frames that draw them have run, and leave no reference on
//               their materials behind
#include "corpus.h"
#include "draw_request.h"
#include "sr_fake_a2.h"
#include "sr_fake_geometry.h"
#include "sr_test_compare.h"
#include "sr_test_pool.h"

#include <algorithm>
#include <cstdio>
#include <random>

using namespace sr;
using sr::fake::Op;
using sr::fake::OpCode;

namespace {

int failures = 0;

void check(bool ok, const char* what, const std::string& detail = std::string()) {
    if (ok) return;
    ++failures;
    printf("  FAIL %s %s\n", what, detail.c_str());
}

// A published model and the files it came from.
struct Published {
    std::string path;
    ModelFiles files;
    StudioHardwareData hardware{};
    MdlView mdl;
    VtxView vtx;
    int numFlexDesc = 0;
};

std::vector<std::unique_ptr<Published>> publishModels(const PackLibrary& library, const std::vector<std::string>& paths, size_t count, fake::FakeMaterialSource& materials,
                                                       fake::FakeGeometryService& geometry) {
    std::vector<std::unique_ptr<Published>> models;
    for (size_t i = 0; i < paths.size() && models.size() < count; i += std::max<size_t>(1, paths.size() / (count * 3))) {
        auto model = std::make_unique<Published>();
        model->path = paths[i];
        if (!library.loadModel(paths[i], model->files) || model->files.vtx.empty() || model->files.vvd.empty()) continue;
        std::string error;
        VvdView vvd;
        ModelData data;
        if (!model->mdl.open(model->files.mdl.data(), model->files.mdl.size(), &error) || !vvd.open(model->files.vvd.data(), model->files.vvd.size(), &error) ||
            !model->vtx.open(model->files.vtx.data(), model->files.vtx.size(), model->mdl, &error) || !prepareModel(model->mdl, vvd, model->vtx, BuildOptions{}, &data, &error))
            continue;
        FinishResult result;
        if (!finishModel(model->mdl, std::move(data), materials, geometry, &model->hardware, &result, &error)) continue;
        model->numFlexDesc = model->mdl.header().numFlexDesc;
        models.push_back(std::move(model));
    }
    return models;
}

void testOverrides() {
    int own = 0, a = 0, b = 0, c = 0;
    OverrideState state;
    check(state.pick(3, &own) == &own, "no override: the model's material");

    state.setByIndex(3, &a, OverrideType::Normal);
    check(state.pick(3, &own) == &a && state.pick(4, &own) == &own, "by-index override applies to its texture index only");
    state.setByIndex(40, &b, OverrideType::Normal);
    check(state.pick(40, &own) == &own, "an index beyond 31 is ignored");

    state.setGlobal(&b);
    check(state.pick(4, &own) == &b && state.pick(3, &own) == &a, "the global replaces the model's materials; a by-index override still wins while the forced type is normal");
    state.setGlobal(nullptr);
    check(state.forced == nullptr && state.pick(4, &own) == &own, "slot 47 with null clears it");

    state.forceOverride(&c, OverrideType::DepthWrite);
    check(state.pick(4, &own) == &c && state.pick(3, &own) == &c, "a typed forced override blocks the by-index ones");
    state.forceOverride(nullptr, OverrideType::DepthWrite);
    check(state.pick(4, &own) == nullptr && state.choose(4, &own).type == OverrideType::DepthWrite, "a depth override without a material, the client's, stays one: the drawer takes a depth material");
    state.forceOverride(nullptr, OverrideType::Normal);
    check(state.pick(4, &own) == &own, "the engine's clear keeps the model's material while no global is set");

    state.setGlobal(&b);
    state.forceOverride(nullptr, OverrideType::Normal);
    check(state.forced == &b, "while a global is set the engine's clear keeps the global (slot 33 with type 0)");
    state.forceOverride(&c, OverrideType::BuildShadows);
    check(state.forced == &b && state.forcedType == OverrideType::BuildShadows, "slot 33 takes the global over its argument while the previous type is normal");
    state.forceOverride(&c, OverrideType::Normal);
    check(state.forced == &c, "with a typed override active slot 33 takes its argument");

    state.resetByIndex();
    state.setGlobal(nullptr);
    state.forceOverride(nullptr, OverrideType::Normal);
    check(state.pick(3, &own) == &own, "slot 49 clears the by-index overrides");
    printf("overrides: truth table checked\n");
}

void testLod(const std::vector<std::unique_ptr<Published>>& models) {
    size_t checked = 0, wrong = 0;
    std::mt19937 random(5);
    for (const auto& model : models) {
        const StudioHardwareData& hardware = model->hardware;
        // A second reading of the switch points from the .vtx the build was made from.
        const VtxBodyPart* bodyPart = model->vtx.bodyPart(0);
        const VtxModel* first = bodyPart ? model->vtx.model(*bodyPart, 0) : nullptr;
        std::vector<float> switchPoints;
        for (int l = 0; l < hardware.numLods; ++l) {
            const VtxModelLod* lod = first ? model->vtx.lod(*first, l) : nullptr;
            switchPoints.push_back(lod ? lod->switchPoint : 0.0f);
        }
        for (int i = 0; i < 40; ++i) {
            const float size = i == 0 ? 0.0f : std::exp(static_cast<float>(random() % 1000) / 100.0f) / 100.0f;
            float metric = 0;
            const int got = computeModelLod(hardware, size, &metric);
            const float expectedMetric = size == 0.0f ? 0.0f : 100.0f / size;
            int last = hardware.numLods - 1;
            if (switchPoints.back() < 0.0f) --last;
            int expected = last;
            for (int l = hardware.rootLod; l < last; ++l)
                if (expectedMetric < switchPoints[static_cast<size_t>(l) + 1]) { expected = l; break; }
            ++checked;
            if (got != expected || metric != expectedMetric) ++wrong;
        }
        float ignored = 0;
        check(resolveDrawLod(hardware, kLodShadow, 100, &ignored) == hardware.numLods - 1, "the shadow LOD is the last");
        check(resolveDrawLod(hardware, 99, 100, &ignored) == hardware.numLods - 1, "a LOD number is clamped to the last");
    }
    printf("lod: %zu choices over %zu models, %zu wrong\n", checked, models.size(), wrong);
    check(wrong == 0, "computeModelLod equals the switch points of the .vtx");
}

// Total indices the draw of (body, skin, lod) must emit, from a second reading of the .mdl: its body parts, models, meshes and skin rows.
uint64_t expectedIndexCount(const Published& model, int body, int skin, int lod) {
    const HardwareModel& hardware = *hardwareModelOf(const_cast<StudioHardwareData*>(&model.hardware));
    const LodGeometry& geometry = hardware.lodGeometry[static_cast<size_t>(lod)];
    const MdlHeader& header = model.mdl.header();
    uint64_t total = 0;
    int meshId = 0;
    for (int b = 0; b < header.numBodyParts; ++b) {
        const MdlBodyPart* part = model.mdl.bodyPart(b);
        const int pick = (body / std::max(part->base, 1)) % std::max(part->numModels, 1);
        for (int m = 0; m < part->numModels; ++m) {
            const MdlModel* mdlModel = model.mdl.model(*part, m);
            if (m == pick) {
                for (int k = 0; k < mdlModel->numMeshes; ++k) {
                    const MdlMesh* mesh = model.mdl.mesh(*mdlModel, k);
                    const MeshSpan& span = geometry.meshes[static_cast<size_t>(meshId + k)];
                    // The mesh draws when its texture (through the skin row) has a material.
                    const int16_t* row = model.mdl.skinFamily(skin < header.numSkinFamilies ? skin : 0);
                    const int texture = row ? row[mesh->material] : 0;
                    if (texture < 0 || texture >= header.numTextures) continue;
                    for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g)
                        for (uint32_t r = 0; r < geometry.groups[g].numRanges; ++r) total += geometry.ranges[geometry.groups[g].firstRange + r].indexCount;
                }
            }
            meshId += mdlModel->numMeshes;
        }
    }
    return total;
}

// ---------------------------------------------------------------------------------------------------------------
// Scenes

struct DrawScript {
    size_t model;
    int body, skin, lod;
    float origin[3];
    std::vector<BoneMatrix> bones;
    std::vector<float> flex, delayed;
    int materialOverride;        // -1 none, else an index into the material pool: a by-index override on texture 0
    int globalOverride;          // -1 none, else a pool index (slot 47)
    float color[3], alpha;
    void* proxy;
};

struct SceneResult {
    std::vector<std::vector<Op>> frames;
    std::vector<void*> proxyOrder;
    size_t waits = 0, freedDraws = 0, pending = 0;
    size_t liveGeometryAfter = 0;
};

struct SceneOptions {
    StudioDrawer::Mode mode = StudioDrawer::Mode::Inline;
    size_t batchSize = 16;
    unsigned workerDelayMicroseconds = 0;
    bool mutateAfterCall = false;
    bool unloadModels = false;
    int frames = 20;
    int drawsPerFrame = 40;
    unsigned seed = 1;
};

std::vector<std::vector<DrawScript>> makeScripts(size_t modelCount, const std::vector<std::unique_ptr<Published>>& models, const SceneOptions& options, std::vector<int>& materialPool) {
    std::mt19937 random(options.seed);
    std::vector<std::vector<DrawScript>> frames(static_cast<size_t>(options.frames));
    for (auto& frame : frames) {
        for (int d = 0; d < options.drawsPerFrame; ++d) {
            DrawScript draw;
            draw.model = random() % modelCount;
            const Published& model = *models[draw.model];
            draw.body = static_cast<int>(random() % 5);
            draw.skin = static_cast<int>(random() % 3);
            const int lodChoices[] = {kLodComputed, kLodComputed, kLodShadow, 0, 1, 2};
            draw.lod = lodChoices[random() % 6];
            for (float& v : draw.origin) v = static_cast<float>(random() % 2000) - 500.0f;
            const int bones = hardwareModelOf(const_cast<StudioHardwareData*>(&model.hardware))->numBones;
            draw.bones.resize(static_cast<size_t>(bones));
            for (BoneMatrix& matrix : draw.bones)
                for (auto& row : matrix.m)
                    for (float& v : row) v = static_cast<float>(random() % 1000) / 500.0f - 1.0f;
            draw.flex.resize(256);
            draw.delayed.resize(256);
            for (size_t i = 0; i < 256; ++i) {
                draw.flex[i] = random() % 3 ? static_cast<float>(random() % 130) / 100.0f - 0.1f : 0.0f;
                draw.delayed[i] = random() % 3 ? static_cast<float>(random() % 130) / 100.0f - 0.1f : 0.0f;
            }
            draw.materialOverride = random() % 4 == 0 ? static_cast<int>(random() % materialPool.size()) : -1;
            draw.globalOverride = random() % 9 == 0 ? static_cast<int>(random() % materialPool.size()) : -1;
            for (float& v : draw.color) v = static_cast<float>(random() % 100) / 100.0f;
            draw.alpha = static_cast<float>(random() % 100) / 100.0f;
            draw.proxy = reinterpret_cast<void*>(static_cast<uintptr_t>(1000 + frame.size()));
            frame.push_back(std::move(draw));
        }
    }
    return frames;
}

SceneResult runScene(const std::vector<std::unique_ptr<Published>>& models, std::vector<int>& materialPool, const SceneOptions& options, fake::FakeGeometryService& geometry,
                     std::vector<StudioHardwareData>* hardware) {
    const auto scripts = makeScripts(models.size(), models, options, materialPool);
    fake::FakeRenderFront front;
    front.geometryIsLive = [&geometry](GeometryHandle handle) {
        const auto* stored = geometry.find(handle);
        return stored && !stored->released;
    };
    test::ThreadPool pool(4, options.workerDelayMicroseconds);
    StudioDrawer drawer(front, pool, options.mode, options.batchSize);
    StudioContext context;
    RetireList retired;
    std::mt19937 random(options.seed + 99);
    SceneResult result;

    for (const auto& frame : scripts) {
        drawer.releaseFinishedFrames(&retired);
        for (DrawScript script : frame) {
            context.setColorModulation(script.color);
            context.setAlphaModulation(script.alpha);
            OverrideState& overrides = context.editOverrides();
            overrides.resetByIndex();
            overrides.setGlobal(script.globalOverride >= 0 ? &materialPool[static_cast<size_t>(script.globalOverride)] : nullptr);
            if (script.materialOverride >= 0) overrides.setByIndex(0, &materialPool[static_cast<size_t>(script.materialOverride)], OverrideType::Normal);

            DrawArgs args;
            args.hardware = &(*hardware)[script.model];
            args.lod = script.lod;
            args.body = script.body;
            args.skin = script.skin;
            std::copy(script.origin, script.origin + 3, args.origin);
            args.bones = script.bones.data();
            args.numBones = static_cast<int>(script.bones.size());
            args.flexWeights = script.flex.data();
            args.flexDelayedWeights = script.delayed.data();
            args.numFlexWeights = 256;
            args.proxyData = script.proxy;
            DrawResults drawResults;
            drawer.drawModel(context, args, &drawResults);

            if (options.mutateAfterCall) {
                // Everything the caller owns is overwritten the moment the call returns.
                for (BoneMatrix& matrix : script.bones) std::memset(&matrix, 0xCD, sizeof matrix);
                std::fill(script.flex.begin(), script.flex.end(), 1e30f);
                std::fill(script.delayed.begin(), script.delayed.end(), -1e30f);
                args = DrawArgs{};
                const float garbage[3] = {9, 9, 9};
                context.setColorModulation(garbage);
                context.setAlphaModulation(-5);
                context.editOverrides().setGlobal(&materialPool[0]);
            }
        }
        if (options.unloadModels) {
            // Unload and rebuild some models that were drawn in this frame.
            for (int u = 0; u < 3; ++u) {
                const size_t victim = random() % models.size();
                if (!(*hardware)[victim].lods) continue;
                drawer.unload(&(*hardware)[victim], &retired);
            }
        }
        drawer.flush();
        front.presentFrame();
        if (random() % 3 == 0) front.executeFrames();   // the render thread runs behind: frames stay in flight
    }
    drawer.flush();
    front.executeFrames();
    drawer.releaseFinishedFrames(&retired);
    result.pending = retired.pending();
    pool.drain();
    result.frames = std::move(front.frames);
    result.proxyOrder = std::move(front.proxyOrder);
    result.waits = front.waits;
    result.freedDraws = front.drawsOfFreedGeometry;
    return result;
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];

    PackLibrary library;
    if (library.mount(defaultPacks(gameDirectory)) == 0) {
        printf("FAIL no packs: the game is not installed here\n");
        return 1;
    }
    const std::vector<std::string> paths = library.modelPaths();

    testOverrides();

    fake::FakeMaterialSource materials;
    fake::FakeGeometryService geometry;
    auto models = publishModels(library, paths, 40, materials, geometry);
    printf("%zu models published\n", models.size());
    if (models.size() < 10) return 1;
    testLod(models);

    std::vector<int> materialPool(5);

    // Selection: indices drawn equal a second reading of the .mdl, with no overrides and the LOD forced.
    {
        fake::FakeRenderFront front;
        test::ThreadPool pool(1, 0);
        StudioDrawer drawer(front, pool, StudioDrawer::Mode::Inline);
        StudioContext context;
        std::mt19937 random(3);
        size_t draws = 0, wrong = 0;
        for (auto& model : models) {
            for (int i = 0; i < 12; ++i) {
                const int body = static_cast<int>(random() % 6), skin = static_cast<int>(random() % 3), lod = static_cast<int>(random() % 2);
                const int effectiveLod = std::clamp(lod, model->hardware.rootLod, model->hardware.numLods - 1);
                std::vector<BoneMatrix> bones(static_cast<size_t>(hardwareModelOf(&model->hardware)->numBones));
                DrawArgs args;
                args.hardware = &model->hardware;
                args.lod = lod;
                args.body = body;
                args.skin = skin;
                args.bones = bones.data();
                args.numBones = static_cast<int>(bones.size());
                const bool drew = drawer.drawModel(context, args, nullptr);
                front.presentFrame();
                front.executeFrames();
                uint64_t indices = 0;
                for (const Op& op : front.frames.back())
                    if (op.code == OpCode::Draw) indices += op.c;
                ++draws;
                if (drew && indices != expectedIndexCount(*model, body, skin, effectiveLod)) ++wrong;
                drawer.releaseFinishedFrames(nullptr);
            }
        }
        printf("selection: %zu draws, %zu differ from the second reading of the .mdl\n", draws, wrong);
        check(wrong == 0, "the meshes drawn for a body and skin equal the .mdl's");
    }
    // Stock asks for translucency after the proxies of each round: a mesh whose proxy makes it translucent after the opaque round has drawn it
    // is drawn once more in the translucent one.
    {
        fake::FakeRenderFront front;
        test::ThreadPool pool(1, 0);
        StudioDrawer drawer(front, pool, StudioDrawer::Mode::Inline);
        StudioContext context;
        size_t calls = 0, calledInDraw = 0, twice = 0, wrong = 0;
        size_t looks = 0;   // proxy calls of one round through the model
        front.proxies = [&](void*) { ++calls; };
        front.materialIsTranslucent = [&](void*) { return calls - calledInDraw >= looks; };   // the last of the first round, and all of the second
        for (auto& model : models) {
            std::vector<BoneMatrix> bones(static_cast<size_t>(hardwareModelOf(&model->hardware)->numBones));
            DrawArgs args;
            args.hardware = &model->hardware;
            args.lod = model->hardware.rootLod;
            args.bones = bones.data();
            args.numBones = static_cast<int>(bones.size());
            const auto bindsOfDraw = [&] {
                calledInDraw = calls;
                const size_t before = front.proxyOrder.size();
                drawer.drawModel(context, args, nullptr);
                front.presentFrame();
                front.executeFrames();
                drawer.releaseFinishedFrames(nullptr);
                return front.proxyOrder.size() - before;
            };
            looks = SIZE_MAX;
            const size_t once = bindsOfDraw();
            if (once == 0) continue;
            looks = calls - calledInDraw;
            wrong += bindsOfDraw() != 2 * once - 1;
            ++twice;
        }
        printf("translucent from a proxy: %zu models drawn in both rounds, %zu with a wrong number of meshes\n", twice, wrong);
        check(twice > 0 && wrong == 0, "a mesh that turns translucent after the opaque round is drawn in both");
    }

    // Static prop colour meshes: each drawn mesh gets the stream of its own index in the LOD, and the draws that follow return to the context's lighting.
    {
        fake::FakeRenderFront front;
        test::ThreadPool pool(1, 0);
        StudioDrawer drawer(front, pool, StudioDrawer::Mode::Inline);
        StudioContext context;
        size_t props = 0, wrong = 0;
        for (auto& model : models) {
            HardwareModel* hw = hardwareModelOf(&model->hardware);
            // The engine's array: one colour mesh per group of every LOD from the root, in the order the groups are numbered.
            size_t numColorMeshes = 0;
            for (int lod = model->hardware.rootLod; lod < model->hardware.numLods; ++lod) numColorMeshes += hw->lodGeometry[static_cast<size_t>(lod)].groups.size();
            std::vector<ColorMeshInfo> colors(numColorMeshes);
            for (size_t id = 0; id < numColorMeshes; ++id) {
                colors[id].mesh = reinterpret_cast<void*>(0x1000 + id);
                colors[id].vertexOffsetInBytes = static_cast<int32_t>(id * 16);
                colors[id].vertexCount = static_cast<int32_t>(id + 1);
            }
            std::vector<BoneMatrix> bones(static_cast<size_t>(hw->numBones));
            DrawArgs args;
            args.hardware = &model->hardware;
            args.lod = model->hardware.rootLod;
            args.bones = bones.data();
            args.numBones = static_cast<int>(bones.size());
            args.colorMeshes = colors.data();
            if (!drawer.drawModel(context, args, nullptr)) continue;
            front.presentFrame();
            front.executeFrames();
            ++props;
            size_t streams = 0, resets = 0;
            bool ordered = true;
            uint64_t lastMesh = 0;
            for (const Op& op : front.frames.back()) {
                if (op.code != OpCode::ColorStream) continue;
                if (op.a == 0) { ++resets; continue; }
                ++streams;
                // The root LOD's groups are numbered first, so its draw sees colour meshes 0 to its group count, each once and in order.
                ordered = ordered && (streams == 1 ? op.a == 0x1000 : op.a > lastMesh) && op.b == (op.a - 0x1000) * 16 && op.c == op.a - 0x1000 + 1;
                lastMesh = op.a;
            }
            wrong += !(ordered && streams > 0 && resets == 1);
            drawer.releaseFinishedFrames(nullptr);
        }
        printf("colour meshes: %zu static props, %zu with a wrong colour stream sequence\n", props, wrong);
        check(props > 0 && wrong == 0, "each group of a prop draws with the colour mesh its number names, then the stream is released");
    }

    // Modes.
    std::vector<StudioHardwareData> hardware;
    for (auto& model : models) hardware.push_back(model->hardware);
    SceneOptions base;
    base.seed = 11;
    const SceneResult reference = runScene(models, materialPool, base, geometry, &hardware);
    size_t drawOps = 0, morphOps = 0;
    for (const auto& frame : reference.frames)
        for (const Op& op : frame) {
            drawOps += op.code == OpCode::Draw;
            morphOps += op.code == OpCode::Morph;
        }
    printf("reference (inline): %zu frames, %zu geometry draws, %zu morph weights\n", reference.frames.size(), drawOps, morphOps);
    check(drawOps > 0, "the scene draws something");

    struct Variant { const char* name; StudioDrawer::Mode mode; size_t batch; unsigned delay; bool mutate; };
    const Variant variants[] = {
        {"parallel, batch 16", StudioDrawer::Mode::Parallel, 16, 0, false},
        {"parallel, batch 1, delayed workers", StudioDrawer::Mode::Parallel, 1, 1500, false},
        {"parallel, batch 7, delayed workers", StudioDrawer::Mode::Parallel, 7, 700, false},
        {"inline, caller overwrites its arguments", StudioDrawer::Mode::Inline, 16, 0, true},
        {"parallel, caller overwrites its arguments", StudioDrawer::Mode::Parallel, 5, 900, true},
    };
    for (const Variant& variant : variants) {
        SceneOptions options = base;
        options.mode = variant.mode;
        options.batchSize = variant.batch;
        options.workerDelayMicroseconds = variant.delay;
        options.mutateAfterCall = variant.mutate;
        const SceneResult result = runScene(models, materialPool, options, geometry, &hardware);
        const bool same = result.frames == reference.frames && result.proxyOrder == reference.proxyOrder;
        printf("%s: %s (%zu render waits)\n", variant.name, same ? "same operations and proxy order" : "DIFFERENT", result.waits);
        check(same, variant.name);
    }

    // Unload while drawn: separate geometry service so that live counts are exact.
    {
        fake::FakeGeometryService stressGeometry;
        fake::FakeMaterialSource stressMaterials;
        auto stressModels = publishModels(library, paths, 30, stressMaterials, stressGeometry);
        std::vector<StudioHardwareData> stressHardware;
        for (auto& model : stressModels) stressHardware.push_back(model->hardware);
        SceneOptions options = base;
        options.mode = StudioDrawer::Mode::Parallel;
        options.workerDelayMicroseconds = 300;
        options.unloadModels = true;
        options.frames = 300;
        options.drawsPerFrame = 25;
        const SceneResult result = runScene(stressModels, materialPool, options, stressGeometry, &stressHardware);
        printf("unload while drawn: %zu frames, %zu draws of freed geometry, %zu retired models left, geometry live %zu of %zu created, %zu bad releases\n", result.frames.size(),
               result.freedDraws, result.pending, stressGeometry.live(), stressGeometry.created, stressGeometry.badReleases);
        check(result.freedDraws == 0, "no draw ever reads geometry that was already released");
        check(result.pending == 0, "every retired model is freed once its frames have run");
        check(stressGeometry.badReleases == 0, "nothing is released twice");
        // What is left live belongs to the models that were never unloaded, and so do the references on the materials.
        size_t expectedLive = 0;
        int expectedHeld = 0;
        for (size_t i = 0; i < stressHardware.size(); ++i)
            if (stressHardware[i].lods) {
                const HardwareModel* model = hardwareModelOf(&stressHardware[i]);
                for (const LodGeometry& lod : model->lodGeometry) expectedLive += lod.geometries.size();
                expectedHeld += test::materialHoldsOf(stressHardware[i]);
            }
        check(stressGeometry.live() == expectedLive, "geometry of unloaded models was released and the rest is intact", std::to_string(stressGeometry.live()) + " vs " + std::to_string(expectedLive));
        check(stressMaterials.held == expectedHeld, "an unloaded model holds no material, the others one reference per material and LOD",
              std::to_string(stressMaterials.held) + " vs " + std::to_string(expectedHeld));
        for (StudioHardwareData& entry : stressHardware) unloadModel(&entry);
        check(stressMaterials.held == 0 && stressMaterials.badReleases == 0, "every material reference is given back once", std::to_string(stressMaterials.held) + " left");
    }

    for (auto& model : models) unloadModel(&model->hardware);
    printf("%s\n", failures ? "FAILED" : "all draw checks hold");
    return failures ? 1 : 0;
}
