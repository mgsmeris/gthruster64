// Offline tests of phase 1 of the studiorender rewrite (docs/studiorender-rewrite.md 5, 9): layouts and slot order, the
// model file views on real models and on mutated bytes, the corpus walk over the game's packs, the recording shim
// against a fake stock DLL, the trace container, the replay with its per-slot mutation detection, and the intent reducer.
//
//   srtest.exe [--game <Garry's Mod folder>] [--no-corpus] [--models <n>]
//
// Exit code 0 when every check holds. Needs the game's VPKs for everything that uses real models; without them those
// sections are reported as skipped and the exit code is 1, so a missing install is never mistaken for a pass.
#include "corpus.h"
#include "sr_intent.h"
#include "sr_replay.h"
#include "sr_scene.h"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <deque>

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const char* what, const std::string& detail = std::string()) {
    ++checks;
    if (ok) return;
    ++failures;
    printf("  FAIL %s%s%s\n", what, detail.empty() ? "" : ": ", detail.c_str());
}
void section(const char* name) { printf("%s\n", name); }

// --- layouts and slot order ------------------------------------------------------------------------------------------

void testSlotOrder() {
    section("slot order");
    using namespace sr;
    check(S_Count == 53 && kStudioRenderSlotCount == 53, "53 slots");
    check(slotOrigin(S_Connect) == SlotOrigin::AppSystem && slotOrigin(S_Shutdown) == SlotOrigin::AppSystem, "IAppSystem slots 0-4");
    check(slotOrigin(S_BeginFrame) == SlotOrigin::Sdk && slotOrigin(S_DrawModelArray) == SlotOrigin::Sdk, "SDK slots 5-46");
    check(slotOrigin(S_SetModelMaterialOverride) == SlotOrigin::GmodOnly && slotOrigin(S_SetRenderMesh) == SlotOrigin::GmodOnly, "GMod slots 47-51");
    check(slotOrigin(S_Destructor) == SlotOrigin::Destructor, "destructor slot 52");

    // Call the fake through its raw vtable: the compiler's order of the virtuals must be the table's.
    fake::HostMaterialPool pool;
    auto* object = new fake::FakeStudioRender(&pool);
    void** vtable = *reinterpret_cast<void***>(object);
    const auto call0 = [&](int slot) { reinterpret_cast<void (*)(void*)>(vtable[slot])(object); };
    const struct { int slot; } noArgument[] = {{S_BeginFrame}, {S_EndFrame}, {S_UnlockFlexWeights}, {S_UnlockBoneMatrices}, {S_ClearAllShadows},
                                               {S_ResetMaterialOverridesByIndex}, {S_Disconnect}, {S_Shutdown}};
    for (const auto& entry : noArgument) {
        call0(entry.slot);
        check(object->lastSlot() == entry.slot, "raw vtable call reaches its slot", std::string(slotName(entry.slot)));
    }
    reinterpret_cast<void (*)(void*, int)>(vtable[S_SetRenderMeshCount])(object, 1);
    check(object->lastSlot() == S_SetRenderMeshCount, "slot 50 is SetRenderMeshCount");
    reinterpret_cast<void (*)(void*, Material*)>(vtable[S_SetModelMaterialOverride])(object, nullptr);
    check(object->lastSlot() == S_SetModelMaterialOverride, "slot 47 is SetModelMaterialOverride");
    const int destroyedBefore = fake::FakeStudioRender::destroyed;
    reinterpret_cast<void (*)(void*, unsigned)>(vtable[S_Destructor])(object, 1);
    check(fake::FakeStudioRender::destroyed == destroyedBefore + 1, "slot 52 is the scalar deleting destructor");
}

// --- model views -----------------------------------------------------------------------------------------------------

struct Game {
    std::string directory;
    std::vector<std::string> packs;
};

void testViews(const sr::PackLibrary& library) {
    section("model views");
    using namespace sr;
    ModelFiles files;
    check(library.loadModel("models/props_c17/oildrum001.mdl", files) && !files.vtx.empty(), "oildrum001 loads");
    if (files.vtx.empty()) return;

    MdlView mdl;
    VvdView vvd;
    VtxView vtx;
    std::string error;
    check(mdl.open(files.mdl.data(), files.mdl.size(), &error) && mdl.validate(nullptr).empty(), "mdl opens and validates", error);
    check(vvd.open(files.vvd.data(), files.vvd.size(), &error) && vvd.validate(nullptr).empty(), "vvd opens and validates", error);
    check(vtx.open(files.vtx.data(), files.vtx.size(), mdl, &error) && vtx.validate(mdl, nullptr).empty(), "vtx opens and validates", error);
    check(vtx.extent() == files.vtx.size() && vvd.extent() <= files.vvd.size(), "extents follow the files' own offsets");

    // Each mutation must be refused, by open() or by validate(), never read past the buffer.
    const auto refused = [&](const char* what, auto mutate) {
        ModelFiles copy = files;
        mutate(copy);
        MdlView m;
        VvdView v;
        VtxView t;
        bool bad = !m.open(copy.mdl.data(), copy.mdl.size(), nullptr) || !m.validate(nullptr).empty();
        bad = bad || !v.open(copy.vvd.data(), copy.vvd.size(), nullptr) || !v.validate(nullptr).empty();
        bad = bad || !t.open(copy.vtx.data(), copy.vtx.size(), m, nullptr) || !t.validate(m, nullptr).empty();
        bad = bad || v.header().checksum != m.header().checksum;     // the three files must belong together
        check(bad, what);
    };
    refused("mdl id", [](ModelFiles& f) { f.mdl[0] ^= 0xFF; });
    refused("mdl version", [](ModelFiles& f) { f.mdl[4] = 7; });
    refused("mdl truncated", [](ModelFiles& f) { f.mdl.resize(f.mdl.size() / 2); });
    refused("mdl body part count", [](ModelFiles& f) { reinterpret_cast<MdlHeader*>(f.mdl.data())->numBodyParts = 1000000; });
    refused("mdl body part offset", [](ModelFiles& f) { reinterpret_cast<MdlHeader*>(f.mdl.data())->bodyPartIndex = 0x7FFFFFF0; });
    refused("vvd id", [](ModelFiles& f) { f.vvd[0] ^= 0xFF; });
    refused("vvd checksum", [](ModelFiles& f) { f.vvd[8] ^= 0xFF; });
    refused("vvd truncated", [](ModelFiles& f) { f.vvd.resize(f.vvd.size() / 2); });
    refused("vtx truncated", [](ModelFiles& f) { f.vtx.resize(f.vtx.size() / 2); });
    refused("vtx checksum", [](ModelFiles& f) { reinterpret_cast<VtxHeader*>(f.vtx.data())->checksum ^= 1; });
    refused("vtx body part count", [](ModelFiles& f) { reinterpret_cast<VtxHeader*>(f.vtx.data())->numBodyParts = 1000000; });

    ByteView bytes(files.mdl.data(), files.mdl.size());
    check(bytes.array<uint32_t>(-4, 1) == nullptr && bytes.array<uint32_t>(static_cast<int64_t>(files.mdl.size()), 1) == nullptr, "views refuse offsets outside");
    check(bytes.text(static_cast<int64_t>(files.mdl.size())) == nullptr, "text refuses an offset at the end");
}

// --- corpus ---------------------------------------------------------------------------------------------------------

void testCorpus(const Game& game, size_t maxModels) {
    section("corpus walk");
    using namespace sr;
    CorpusOptions options;
    options.packs = game.packs;
    options.maxModels = maxModels;
    const auto start = std::chrono::steady_clock::now();
    const CorpusReport report = walkCorpus(options);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    printf("  %zu packs, %zu .mdl (%zu with geometry, %zu without, %zu unreadable), %zu flexed, %zu with eyes, %zu with fixups, %zu multi-LOD\n",
           report.packsMounted, report.mdlFiles, report.withGeometry, report.withoutGeometry, report.unreadable, report.flexedModels,
           report.eyeModels, report.modelsWithFixups, report.multiLodModels);
    printf("  versions %d-%d, %lld meshes, %lld strip groups, %lld strips, %lld vertices, %lld indices, %.1f s\n", report.minVersion, report.maxVersion,
           static_cast<long long>(report.meshes), static_cast<long long>(report.stripGroups), static_cast<long long>(report.strips),
           static_cast<long long>(report.vertices), static_cast<long long>(report.indices), seconds);
    for (const std::string& line : report.failureLines) printf("  %s\n", line.c_str());
    check(report.packsMounted > 0 && report.mdlFiles > 0, "packs mounted and models found");
    check(report.failures == 0, "every model's three files validate", std::to_string(report.failures) + " failures");
    check(report.unreadable == 0, "every listed model is readable");
    check(report.meshVertexSumMismatch == 0 && report.meshLodCountMismatch == 0, "mesh vertex counts agree with the model and its LOD counts");
    check(report.compressedVvd == 0, "no compressed vertex files");
}

// --- shim, trace, replay ---------------------------------------------------------------------------------------------

std::vector<sr::scene::Model> pickModels(const sr::PackLibrary& library, size_t wanted) {
    std::vector<sr::scene::Model> models;
    const std::vector<std::string> paths = library.modelPaths();
    std::vector<std::string> chosen = {"models/alyx.mdl", "models/props_c17/oildrum001.mdl", "models/humans/group01/male_01.mdl"};
    for (size_t i = 0; i < paths.size() && chosen.size() < wanted; i += 97) chosen.push_back(paths[i]);
    models.reserve(chosen.size());     // the host data cache holds addresses into these
    for (const std::string& path : chosen) {
        sr::ModelFiles files;
        if (!library.loadModel(path, files) || files.vtx.empty() || files.vvd.empty()) continue;
        sr::scene::Model model;
        model.mdl = std::move(files.mdl);
        model.vtx = std::move(files.vtx);
        model.vvd = std::move(files.vvd);
        models.push_back(std::move(model));
    }
    return models;
}

struct Mutated {
    uint64_t bit;
    int slot;
    bool contained;      // false when a changed result legitimately changes what later calls return
};

void testShimAndReplay(const sr::PackLibrary& library) {
    section("recording shim, trace and replay");
    using namespace sr;
    std::vector<scene::Model> models = pickModels(library, 14);
    check(models.size() >= 6, "models picked for the scene", std::to_string(models.size()));
    if (models.empty()) return;

    // Record the scene through the proxy against the fake stock object.
    fake::HostMaterialPool pool;
    fake::FakeStudioRender stock(&pool);
    StubDataCache hostCache;
    for (scene::Model& model : models) hostCache.add(model.mdl.data(), model.vvd.data());

    conform::Writer writer;
    writer.openMemory(kTraceMagic);
    Recorder recorder(&writer);
    StudioProxy proxy = makeStudioProxy(&stock, &recorder);
    DataCacheProxy cacheProxy = makeDataCacheProxy(hostCache.object(), &recorder);
    // The proxy has the vtable shape of the interface; this is how the engine's calls reach it.
    IStudioRenderGMod* facade = reinterpret_cast<IStudioRenderGMod*>(&proxy);
    check(facade->Connect(StubDataCache::factoryFor(&cacheProxy)), "proxied Connect reaches the stock object");
    check(facade->Init() == 0, "proxied Init");

    scene::Scene scene(facade, &stock, 20260101);
    scene.load(models);
    scene.frames(models, 60);
    scene.unload(models);
    const scene::Report& report = scene.report();
    check(report.wrongSlot == 0, "every call reached the slot it was made on", std::to_string(report.wrongSlot));
    std::string uncovered;
    for (int slot = 0; slot < kStudioRenderSlotCount; ++slot) {
        const bool outOfScope = slot <= S_Shutdown || slot == S_GetTriangles || slot == S_Destructor;
        if (!outOfScope && report.slotCalls[slot] == 0) uncovered += std::string(" ") + slotName(slot);
    }
    check(uncovered.empty(), "the scene calls every replayable slot", uncovered);
    printf("  scene: %zu calls, %llu records\n", report.calls, static_cast<unsigned long long>(writer.count()));

    // Trace container.
    const std::string& bytes = writer.memory();
    conform::Trace trace;
    check(trace.parse(bytes.data(), bytes.size(), kTraceMagic) && !trace.truncated, "trace parses");
    check(trace.recs.size() == writer.count(), "every record is read back", std::to_string(trace.recs.size()));
    check(std::is_sorted(trace.recs.begin(), trace.recs.end(), [](const conform::Rec& a, const conform::Rec& b) { return a.seq < b.seq; }), "records are in call order");
    conform::Trace cut;
    check(cut.parse(bytes.data(), bytes.size() - 1, kTraceMagic) && cut.truncated && cut.recs.size() + 1 == trace.recs.size(), "a truncated last record is dropped and flagged");
    conform::Trace foreign;
    check(!foreign.parse(bytes.data(), bytes.size()) && foreign.error == "bad magic", "a trace of another interface set is refused");
    size_t withModelBytes = 0, withVertexBytes = 0;
    for (const conform::Rec& rec : trace.recs) {
        if (rec.iface() == kIfaceStudioRender && rec.slot() == S_LoadModel && rec.f.size() > 2 && rec.f[1].tag == conform::TAG_BYTES) ++withModelBytes;
        if (rec.iface() == kIfaceDataCache && rec.slot() == kDataCacheCacheVertexData && rec.f.size() > 2 && rec.f[2].tag == conform::TAG_BYTES) ++withVertexBytes;
    }
    check(withModelBytes == models.size() && withVertexBytes == models.size(), "each model's files are in the trace once", std::to_string(withModelBytes) + "/" + std::to_string(withVertexBytes));

    // Replay against a fresh fake: no differences.
    const auto replayAgainst = [&](uint64_t mutations) {
        fake::HostMaterialPool freshPool;
        fake::FakeStudioRender candidate(&freshPool, mutations);
        Replayer replayer(trace);
        candidate.Connect(StubDataCache::factoryFor(replayer.dataCache()));
        return replayer.run(&candidate);
    };
    const ReplayResult clean = replayAgainst(0);
    printf("  replay: %zu records, %zu replayed, %zu skipped (lifecycle), %zu skipped (other), %zu differences\n", clean.records, clean.replayed,
           clean.skippedLifecycle, clean.skippedOther, clean.diffs);
    for (const std::string& line : clean.lines) printf("    %s\n", line.c_str());
    check(clean.diffs == 0, "replay against a fresh fake has no differences");
    check(clean.skippedOther == 0, "no record is skipped for a missing model or handle", std::to_string(clean.skippedOther));
    std::string notReplayed;
    for (int slot = S_BeginFrame; slot < kStudioRenderSlotCount; ++slot)
        if (slot != S_GetTriangles && slot != S_Destructor && clean.slotRecords[slot] != clean.slotReplayed[slot]) notReplayed += std::string(" ") + slotName(slot);
    check(notReplayed.empty(), "every recorded slot is replayed", notReplayed);

    // Replay against fakes with one deliberate mutation each: reported on its own slot.
    static const Mutated mutations[] = {
        {fake::kMutGetNumLods, S_GetNumLods, true},
        {fake::kMutGetLodSwitchValue, S_GetLodSwitchValue, true},
        {fake::kMutComputeModelLod, S_ComputeModelLod, true},
        {fake::kMutComputeLighting, S_ComputeLighting, true},
        {fake::kMutComputeLightingConst, S_ComputeLightingConstDirectional, true},
        {fake::kMutDrawModelLod, S_DrawModel, true},
        {fake::kMutStaticPropLod, S_DrawModelStaticProp, true},
        {fake::kMutGetMaterialList, S_GetMaterialList, true},
        {fake::kMutGetMaterialListFromBody, S_GetMaterialListFromBodyAndSkin, true},
        {fake::kMutGetNumAmbientSamples, S_GetNumAmbientLightSamples, true},
        {fake::kMutAmbientDirections, S_GetAmbientLightDirections, true},
        {fake::kMutGetCurrentConfig, S_GetCurrentConfig, true},
        {fake::kMutLoadModelLods, S_LoadModel, false},
        {fake::kMutCreateDecalListNull, S_CreateDecalList, true},
        {fake::kMutLockBoneMatricesNull, S_LockBoneMatrices, true},
        {fake::kMutLockFlexWeightsNull, S_LockFlexWeights, true},
        {fake::kMutPerfStats, S_GetPerfStats, true},
        {fake::kMutDrawModelArrayLod, S_DrawModelArray, true},
        {fake::kMutDecalsLod, S_DrawStaticPropDecals, true},
        {fake::kMutShadowsLod, S_DrawStaticPropShadows, true},
        {fake::kMutDrawModelResultsLod, S_DrawModel, true},
        {fake::kMutLoadModelSwitchPoint, S_LoadModel, false},
    };
    for (const Mutated& mutation : mutations) {
        const ReplayResult result = replayAgainst(mutation.bit);
        const bool reported = result.slotDiffs[mutation.slot] > 0;
        size_t elsewhere = 0;
        for (int slot = 0; slot < kStudioRenderSlotCount; ++slot)
            if (slot != mutation.slot) elsewhere += result.slotDiffs[slot];
        check(reported, "mutation is reported on its slot", slotName(mutation.slot));
        if (mutation.contained) check(elsewhere == 0, "mutation is reported on no other slot", std::string(slotName(mutation.slot)) + ": " + std::to_string(elsewhere));
    }
}

// --- intent reducer --------------------------------------------------------------------------------------------------

sr::MeshVertex vertexAt(float x, float y, float z, int bone0, int bone1 = -1) {
    sr::MeshVertex v;
    v.position = {x, y, z};
    v.normal = {0, 0, 1};
    v.numBones = bone1 < 0 ? 1 : 2;
    v.bone[0] = static_cast<uint8_t>(bone0);
    v.weight[0] = bone1 < 0 ? 1.0f : 0.75f;
    if (bone1 >= 0) {
        v.bone[1] = static_cast<uint8_t>(bone1);
        v.weight[1] = 0.25f;
    }
    return v;
}

void translate(sr::Matrix3x4& matrix, float x, float y, float z) {
    memset(matrix, 0, sizeof(sr::Matrix3x4));
    matrix[0][0] = matrix[1][1] = matrix[2][2] = 1.0f;
    matrix[0][3] = x;
    matrix[1][3] = y;
    matrix[2][3] = z;
}

void testIntentSynthetic() {
    section("intent reducer, synthetic");
    using namespace sr;
    MeshGeometry quad;
    quad.vertexFormat = 0x1234;
    quad.vertices = {vertexAt(0, 0, 0, 1), vertexAt(1, 0, 0, 1, 2), vertexAt(1, 1, 0, 2), vertexAt(0, 1, 0, 2, 1)};

    const auto reduce = [&](const char* material, std::vector<uint16_t> indices, Primitive primitive, int splitAt, float boneShift) {
        IntentReducer reducer;
        Matrix3x4 matrix;
        translate(matrix, 0, 0, 0);
        reducer.setNumBoneWeights(2);
        reducer.loadBoneMatrix(1, matrix);
        translate(matrix, boneShift, 2, 0);
        reducer.loadBoneMatrix(2, matrix);
        MeshGeometry geometry = quad;
        geometry.indices = std::move(indices);
        const int count = static_cast<int>(geometry.indices.size());
        reducer.meshCreated(&geometry, geometry);
        reducer.setMaterial(material);
        reducer.beginGroup();
        if (splitAt > 0 && splitAt < count) {
            reducer.draw(&geometry, primitive, 0, splitAt);
            reducer.draw(&geometry, primitive, splitAt, count - splitAt);
        } else {
            reducer.draw(&geometry, primitive, 0, count);
        }
        return reducer.endGroup();
    };

    const auto list = reduce("a", {0, 1, 2, 0, 2, 3}, Primitive::TriangleList, 0, 5.0f);
    check(list.size() == 1 && list[0].triangles == 2, "a quad is two triangles");
    check(reduce("a", {0, 1, 2, 0, 2, 3}, Primitive::TriangleList, 3, 5.0f) == list, "the same triangles in two draws");
    check(reduce("a", {0, 2, 3, 0, 1, 2}, Primitive::TriangleList, 0, 5.0f) == list, "the same triangles in another order");
    check(reduce("a", {2, 0, 1, 3, 0, 2}, Primitive::TriangleList, 0, 5.0f) == list, "the same triangles starting at another corner");
    check(reduce("a", {0, 1, 2, 0, 2, 3}, Primitive::TriangleList, 0, 6.0f) != list, "a different bone matrix is another intent");
    check(reduce("b", {0, 1, 2, 0, 2, 3}, Primitive::TriangleList, 0, 5.0f) != list, "a different material is another intent");
    check(reduce("a", {0, 1, 2}, Primitive::TriangleList, 0, 5.0f) != list, "a missing triangle is another intent");
    check(reduce("a", {0, 1, 3, 0, 2, 3}, Primitive::TriangleList, 0, 5.0f) != list, "a wrong index is another intent");

    // A strip of four vertices is the triangles (0 1 2) and (2 1 3) with their winding restored.
    const auto strip = reduce("s", {0, 1, 3, 2}, Primitive::TriangleStrip, 0, 5.0f);
    const auto equivalent = reduce("s", {0, 1, 3, 3, 1, 2}, Primitive::TriangleList, 0, 5.0f);
    check(strip.size() == 1 && strip[0].triangles == 2 && strip[0].hash == equivalent[0].hash, "a strip equals its triangle list");

    IntentReducer unknown;
    unknown.draw(&quad, Primitive::TriangleList, 0, 3);
    check(unknown.unknownMeshDraws() == 1, "a draw of an unknown mesh is counted");
}

void testIntentRealModel(const sr::PackLibrary& library) {
    section("intent reducer, real model");
    using namespace sr;
    ModelFiles files;
    if (!library.loadModel("models/humans/group01/male_01.mdl", files) || files.vtx.empty()) {
        check(false, "male_01 loads");
        return;
    }
    MdlView mdl;
    VvdView vvd;
    VtxView vtx;
    check(mdl.open(files.mdl.data(), files.mdl.size(), nullptr) && vvd.open(files.vvd.data(), files.vvd.size(), nullptr) &&
          vtx.open(files.vtx.data(), files.vtx.size(), mdl, nullptr), "male_01 opens");

    // LOD 0 vertices after the fixups.
    int64_t rawCount = 0;
    const VvdVertex* raw = vvd.vertices(&rawCount);
    std::vector<VvdVertex> flat;
    if (vvd.header().numFixups == 0) {
        flat.assign(raw, raw + vvd.header().numLodVertexes[0]);
    } else {
        for (int f = 0; f < vvd.header().numFixups; ++f) {
            const VvdFixup* fixup = vvd.fixup(f);
            if (fixup && fixup->lod >= 0) flat.insert(flat.end(), raw + fixup->sourceVertexId, raw + fixup->sourceVertexId + fixup->numVertexes);
        }
    }
    check(!flat.empty(), "LOD 0 vertices are rebuilt from the vvd");

    const VtxBodyPart* bodyPart = vtx.bodyPart(0);
    const VtxModel* model = bodyPart ? vtx.model(*bodyPart, 0) : nullptr;
    const VtxModelLod* lod = model ? vtx.lod(*model, 0) : nullptr;
    const MdlBodyPart* mdlBodyPart = mdl.bodyPart(0);
    const MdlModel* mdlModel = mdlBodyPart ? mdl.model(*mdlBodyPart, 0) : nullptr;
    check(lod && mdlModel, "body part 0, model 0, LOD 0 exist");
    if (!lod || !mdlModel) return;

    constexpr int kBonesUsed = 50;
    struct Draw { MeshGeometry geometry; std::string material; };
    std::vector<Draw> draws;
    for (int m = 0; m < lod->numMeshes; ++m) {
        const VtxMesh* mesh = vtx.mesh(*lod, m);
        const MdlMesh* mdlMesh = mdl.mesh(*mdlModel, m);
        if (!mesh || !mdlMesh) continue;
        for (int g = 0; g < mesh->numStripGroups; ++g) {
            const VtxStripGroup* group = vtx.stripGroup(*mesh, g);
            const VtxVertex* verts = group ? vtx.vertices(*group) : nullptr;
            const VtxIndex* indices = group ? vtx.indices(*group) : nullptr;
            if (!verts || !indices) continue;
            Draw draw;
            draw.material = "material" + std::to_string(mdlMesh->material);
            draw.geometry.vertexFormat = 7;
            for (int v = 0; v < group->numVerts; ++v) {
                const int64_t source = mdlModel->vertexIndex / static_cast<int64_t>(sizeof(VvdVertex)) + mdlMesh->vertexOffset + verts[v].origMeshVertId;
                if (source < 0 || source >= static_cast<int64_t>(flat.size())) { check(false, "vertex source inside the vvd"); return; }
                const VvdVertex& in = flat[static_cast<size_t>(source)];
                MeshVertex out;
                out.position = in.position;
                out.normal = in.normal;
                out.numBones = in.numBones;
                for (int k = 0; k < kMaxBonesPerVertex; ++k) {
                    out.bone[k] = static_cast<uint8_t>(in.bone[k] % kBonesUsed);
                    out.weight[k] = in.weight[k];
                }
                draw.geometry.vertices.push_back(out);
            }
            for (int i = 0; i < group->numIndices; ++i) draw.geometry.indices.push_back(indices[i].value);
            draws.push_back(std::move(draw));
        }
    }
    check(!draws.empty(), "the model has strip groups");

    const auto reduce = [&](const std::vector<int>& permutation, bool split, int shiftedBone) {
        IntentReducer reducer;
        reducer.setNumBoneWeights(3);
        for (int b = 0; b < kBonesUsed; ++b) {
            Matrix3x4 matrix;
            translate(matrix, static_cast<float>(b) * 0.5f + (b == shiftedBone ? 1.0f : 0.0f), static_cast<float>(b % 7), 1.0f);
            matrix[0][1] = 0.01f * static_cast<float>(b);
            reducer.loadBoneMatrix(permutation[static_cast<size_t>(b)], matrix);
        }
        reducer.beginGroup();
        std::deque<MeshGeometry> storage;
        for (const Draw& draw : draws) {
            storage.push_back(draw.geometry);
            MeshGeometry& geometry = storage.back();
            for (MeshVertex& v : geometry.vertices)
                for (int k = 0; k < kMaxBonesPerVertex; ++k) v.bone[k] = static_cast<uint8_t>(permutation[v.bone[k]]);
            reducer.meshCreated(&geometry, geometry);
            reducer.setMaterial(draw.material);
            const int count = static_cast<int>(geometry.indices.size());
            if (split && count >= 6) {
                const int half = (count / 6) * 3;
                reducer.draw(&geometry, Primitive::TriangleList, 0, half);
                reducer.draw(&geometry, Primitive::TriangleList, half, count - half);
            } else {
                reducer.draw(&geometry, Primitive::TriangleList, 0, count);
            }
        }
        check(reducer.unknownMeshDraws() == 0 && reducer.outOfRangeIndices() == 0, "no unknown mesh or index");
        return reducer.endGroup();
    };

    std::vector<int> identity(kBonesUsed), reversed(kBonesUsed);
    for (int b = 0; b < kBonesUsed; ++b) { identity[static_cast<size_t>(b)] = b; reversed[static_cast<size_t>(b)] = kBonesUsed - 1 - b; }
    const auto base = reduce(identity, false, -1);
    uint64_t triangles = 0;
    for (const Intent& intent : base) triangles += intent.triangles;
    printf("  %zu draws, %zu intents, %llu triangles\n", draws.size(), base.size(), static_cast<unsigned long long>(triangles));
    check(triangles > 100, "the model reduces to triangles");
    check(reduce(identity, true, -1) == base, "splitting the draws leaves the intent");
    check(reduce(reversed, false, -1) == base, "another palette slot assignment leaves the intent");
    check(reduce(reversed, true, -1) == base, "both together leave the intent");
    check(reduce(identity, false, flat.front().bone[0] % kBonesUsed) != base, "a changed bone matrix changes the intent");
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    bool corpus = true;
    size_t maxModels = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (argument == "--no-corpus") corpus = false;
        else if (argument == "--models" && i + 1 < argc) maxModels = static_cast<size_t>(atoll(argv[++i]));
        else { printf("usage: srtest [--game <folder>] [--no-corpus] [--models <n>]\n"); return 2; }
    }

    printf("layouts\n");
    check(sizeof(sr::DrawModelInfo) == 0x1F0 && sizeof(sr::DrawModelResults) == 0x78 && sizeof(sr::StudioRenderConfig) == 0x38, "shared struct sizes");
    check(sizeof(sr::MdlModel) == 0x94 && sizeof(sr::MdlMesh) == 0x74 && sizeof(sr::MdlEyeball) == 0xAC && sizeof(sr::MdlTexture) == 0x40, "file strides");
    testSlotOrder();

    Game game;
    game.directory = gameDirectory;
    game.packs = sr::defaultPacks(gameDirectory);
    sr::PackLibrary library;
    const bool haveGame = library.mount(game.packs) > 0;
    if (!haveGame) {
        printf("SKIPPED real-model sections: no packs under %s\n", gameDirectory.c_str());
        ++failures;
    } else {
        testViews(library);
        if (corpus) testCorpus(game, maxModels);
        testShimAndReplay(library);
        testIntentRealModel(library);
    }
    testIntentSynthetic();

    printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
