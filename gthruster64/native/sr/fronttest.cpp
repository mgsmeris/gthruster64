// Offline test of the 53-slot front (studio_front.h) and the pieces behind its slots:
//   layout     the slot order against the vtable of the stock studiorender.dll, and the front called by raw slot index
//   lighting   slots 37 and 38 against a literal transliteration of the stock instruction sequences, over random inputs
//   decals     decal operations in the recorded stream: ticket order, limits, the same operations inline and parallel
//   shadows    shadow passes in the recorded stream
//   eyes       the eye parameters for a given eyeball
#include "corpus.h"
#include "eyes.h"
#include "lighting.h"
#include "sr_fake_a2.h"
#include "sr_fake_geometry.h"
#include "sr_test_pool.h"
#include "studio_front.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>

using namespace sr;
using sr::fake::Op;
using sr::fake::OpCode;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const char* what, const std::string& detail = std::string()) {
    ++checks;
    if (ok) return;
    ++failures;
    printf("  FAIL %s %s\n", what, detail.c_str());
}

// ---------------------------------------------------------------------------------------------------------------
// Layout

constexpr size_t kSlots = 53;
constexpr uint64_t kStockImageBase = 0x180000000ull;
constexpr uint32_t kStockSlotRva[kSlots] = {
    0x608b0, 0x610a0, 0x63900, 0x62e80, 0x65060, 0x5fef0, 0x0da40, 0x638e0, 0x65390, 0x62390, 0x63570, 0x650f0, 0x0da40, 0x64e20, 0x62840, 0x62380, 0x64cd0, 0x64c50,
    0x64ea0, 0x65000, 0x637e0, 0x0da40, 0x63770, 0x0da40, 0x62850, 0x623c0, 0x64e40, 0x64e00, 0x64c40, 0x610f0, 0x617a0, 0x618c0, 0x61ab0, 0x61bb0, 0x60ad0, 0x60ae0,
    0x5f8d0, 0x28020, 0x28390, 0x5fc30, 0x60340, 0x60820, 0x62860, 0x27200, 0x623e0, 0x62640, 0x61760, 0x61d00, 0x61be0, 0x620a0, 0x61ce0, 0x61c90, 0x5f860};
constexpr int kDecalLimit = 5;
constexpr size_t kSlotMatStub = 7, kSlotDrawModel = 29;

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
}

uint64_t readQword(const std::vector<uint8_t>& bytes, size_t offset) {
    uint64_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}

void testStockVtable(const std::string& gameDirectory) {
    const std::vector<uint8_t> dll = readFile(gameDirectory + "\\bin\\win64\\studiorender.dll");
    if (dll.size() < kSlots * 8) {
        printf("layout: studiorender.dll not found, stock table check skipped\n");
        return;
    }
    // The table is contiguous in the file whatever the section's raw offset: find slot 7, confirm slot 29 and read the rest.
    const uint64_t first = kStockImageBase + kStockSlotRva[kSlotMatStub];
    size_t table = 0;
    bool found = false;
    for (size_t i = kSlotMatStub * 8; i + (kSlots - kSlotMatStub) * 8 <= dll.size() && !found; i += 8)
        if (readQword(dll, i) == first && readQword(dll, i + (kSlotDrawModel - kSlotMatStub) * 8) == kStockImageBase + kStockSlotRva[kSlotDrawModel]) {
            table = i - kSlotMatStub * 8;
            found = true;
        }
    check(found, "the stock vtable of VStudioRender025 is in the DLL");
    if (!found) return;
    size_t same = 0;
    for (size_t slot = 0; slot < kSlots; ++slot) same += readQword(dll, table + slot * 8) == kStockImageBase + kStockSlotRva[slot];
    check(same == kSlots, "the slot table matches the stock vtable", std::to_string(same) + " of 53");
    printf("layout: stock vtable at file offset 0x%zx, %zu of %zu slots as listed\n", table, same, kSlots);
}

// ---------------------------------------------------------------------------------------------------------------
// Lighting: the stock sequences, written out operation by operation.

struct V { float x, y, z; };

float stockFalloff(const LightDesc& light, const V& delta) {
    constexpr float kEps = 1.1920929e-07f;
    const float d2 = (delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z;
    if (light.range != 0.0f && d2 > light.range * light.range) return 0.0f;
    const float d = std::sqrt(d2);
    switch (light.flags & 7) {
    case 0: return 1.0f / kEps;
    case 1: return 1.0f / light.attenuation0;
    case 2: return 1.0f / (d * light.attenuation1 + kEps);
    case 3: return 1.0f / (d * light.attenuation1 + light.attenuation0);
    case 4: return 1.0f / (d2 * light.attenuation2 + kEps);
    case 5: return 1.0f / (d2 * light.attenuation2 + light.attenuation0);
    case 6: return 1.0f / ((d2 * light.attenuation2 + d * light.attenuation1) + kEps);
    default: return 1.0f / (d2 * light.attenuation2 + (light.attenuation0 + d * light.attenuation1));
    }
}

V stockLighting(const Vec3* ambient, int count, const LightDesc* lights, const V& p, const V& n, const float* constAmount) {
    constexpr float kEps = 1.1920929e-07f;
    const float nx2 = n.x * n.x, ny2 = n.y * n.y, nz2 = n.z * n.z;
    const Vec3& cx = n.x > 0 ? ambient[0] : ambient[1];
    const Vec3& cy = n.y > 0 ? ambient[2] : ambient[3];
    const Vec3& cz = n.z > 0 ? ambient[4] : ambient[5];
    V result = {nx2 * cx.x, nx2 * cx.y, nx2 * cx.z};
    result = {ny2 * cy.x + result.x, ny2 * cy.y + result.y, ny2 * cy.z + result.z};
    result = {nz2 * cz.x + result.x, nz2 * cz.y + result.y, nz2 * cz.z + result.z};
    for (int i = 0; i < std::min(count, 4); ++i) {
        const LightDesc& light = lights[i];
        if (light.type == 0) continue;
        V delta = light.type == 2 ? V{-light.direction.x, -light.direction.y, -light.direction.z} : V{light.position.x - p.x, light.position.y - p.y, light.position.z - p.z};
        const float falloff = stockFalloff(light, delta);
        const float scale = 1.0f / (std::sqrt((delta.x * delta.x + delta.y * delta.y) + delta.z * delta.z) + kEps);
        delta = {delta.x * scale, delta.y * scale, delta.z * scale};
        float strength = 0;
        if (light.type == 1 || light.type == 3) {
            const float lambert = (delta.y * n.y + delta.x * n.x) + delta.z * n.z;
            const float point = constAmount ? *constAmount : lambert;
            if (light.type == 1) {
                strength = std::max(point, 0.0f) * falloff;
            } else if (point >= 0.0f) {
                const float cosine = -((delta.y * light.direction.y + delta.x * light.direction.x) + delta.z * light.direction.z);
                float spot;
                if (cosine <= light.phiDot) spot = 0.0f;
                else if (cosine >= light.thetaDot) spot = point;
                else {
                    const float ratio = (cosine - light.phiDot) / (light.thetaDot - light.phiDot);
                    spot = light.falloff == 1.0f || light.falloff == 0.0f ? ratio * point : static_cast<float>(std::pow(static_cast<double>(ratio), static_cast<double>(light.falloff)) * static_cast<double>(point));
                }
                strength = spot * falloff;
            }
        } else {
            const float lambert = -((light.direction.y * n.y + light.direction.x * n.x) + light.direction.z * n.z);
            strength = std::max(constAmount ? *constAmount : lambert, 0.0f) * falloff;
        }
        if (strength > 0.0f) result = {strength * light.color.x + result.x, strength * light.color.y + result.y, strength * light.color.z + result.z};
    }
    return result;
}

void testLighting() {
    std::mt19937 random(21);
    auto real = [&](float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; };
    size_t compared = 0, differ = 0;
    for (int trial = 0; trial < 20000; ++trial) {
        Vec3 ambient[6];
        for (Vec3& c : ambient) c = {real(0, 2), real(0, 2), real(0, 2)};
        LightDesc lights[6] = {};
        const int count = static_cast<int>(random() % 6);
        for (LightDesc& light : lights) {
            light.type = static_cast<int>(random() % 4);
            light.color = {real(0, 3), real(0, 3), real(0, 3)};
            light.position = {real(-200, 200), real(-200, 200), real(-200, 200)};
            V d = {real(-1, 1), real(-1, 1), real(-1, 1)};
            const float length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) + 0.01f;
            light.direction = {d.x / length, d.y / length, d.z / length};
            light.range = random() % 3 ? 0.0f : real(50, 400);
            light.falloff = random() % 3 ? static_cast<float>(random() % 2) : real(0.2f, 4);
            light.attenuation0 = real(0.1f, 2);
            light.attenuation1 = real(0, 0.05f);
            light.attenuation2 = real(0, 0.001f);
            light.phiDot = real(0.1f, 0.6f);
            light.thetaDot = light.phiDot + real(0.05f, 0.4f);
            light.flags = random() % 8;
        }
        V n = {real(-1, 1), real(-1, 1), real(-1, 1)};
        const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z) + 0.01f;
        n = {n.x / length, n.y / length, n.z / length};
        const V p = {real(-100, 100), real(-100, 100), real(-100, 100)};
        const float amount = real(-0.5f, 1.5f);
        const bool constant = trial & 1;
        const V expected = stockLighting(ambient, count, lights, p, n, constant ? &amount : nullptr);
        const Vec3 got = constant ? computeLightingConstDirectional(ambient, count, lights, {p.x, p.y, p.z}, {n.x, n.y, n.z}, amount)
                                  : computeLighting(ambient, count, lights, {p.x, p.y, p.z}, {n.x, n.y, n.z});
        ++compared;
        if (std::memcmp(&expected, &got, sizeof expected) != 0) ++differ;
    }
    printf("lighting: %zu random cases, %zu differ from the stock sequences\n", compared, differ);
    check(differ == 0, "ComputeLighting and ComputeLightingConstDirectional equal the stock arithmetic bit for bit");

    const Vec3 white[6] = {{1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}};
    const Vec3 up = computeLighting(white, 0, nullptr, {0, 0, 0}, {0, 0, 1});
    check(up.x == 1.0f && up.y == 1.0f && up.z == 1.0f, "a unit normal in a white cube gets white");
}

// ---------------------------------------------------------------------------------------------------------------
// The front over fakes

class FakeDirect final : public DirectPath {
public:
    void flush() override { ++flushes; }
    void drawLines(const DebugLine*, size_t count) override { lines += count; }
    void drawRenderMesh(void*, void*, const float*) override { ++renderMeshes; }
    void* modelStatsMaterial() override { return &statsMaterial; }
    size_t flushes = 0, lines = 0, renderMeshes = 0;
    int statsMaterial = 0;
};

class FakeFiles final : public ModelFileSource {
public:
    bool inputs(const void* studioHdr, const void*, PrepareInputs* out) override {
        const auto found = files.find(studioHdr);
        if (found == files.end()) return false;
        const ModelFiles& model = *found->second;
        auto keep = [](const std::vector<uint8_t>& bytes) { return std::shared_ptr<const void>(std::make_shared<std::vector<uint8_t>>(bytes), bytes.data()); };
        out->mdl = keep(model.mdl);
        out->vvd = keep(model.vvd);
        out->vtx = keep(model.vtx);
        out->mdlSize = model.mdl.size();
        out->vvdSize = model.vvd.size();
        out->vtxSize = model.vtx.size();
        return true;
    }
    const void* studioHeader(MdlHandle) override { return nullptr; }
    std::map<const void*, const ModelFiles*> files;
};

struct FrontRig {
    FrontRig(StudioDrawer::Mode mode, unsigned threads) : pool(threads, 0), front(nullptr) {
        FrontServices services;
        services.front = &render;
        services.jobs = &pool;
        services.materials = &materials;
        services.geometry = &geometry;
        services.files = &files;
        services.direct = &direct;
        services.mode = mode;
        front.attach(services);
    }
    fake::FakeRenderFront render;
    test::ThreadPool pool;
    fake::FakeMaterialSource materials;
    fake::FakeGeometryService geometry;
    FakeFiles files;
    FakeDirect direct;
    StudioRenderFront front;
};

template <typename Fn>
Fn slot(IStudioRenderGMod& object, size_t index) {
    void** table = *reinterpret_cast<void***>(&object);
    return reinterpret_cast<Fn>(table[index]);
}

void testSlots() {
    FrontRig rig(StudioDrawer::Mode::Inline, 1);
    IStudioRenderGMod& front = rig.front;
    constexpr size_t kGetNumAmbient = 14, kGetAmbientDirections = 15, kSetColor = 27, kSetAlpha = 28;
    check(slot<int (*)(void*)>(front, kGetNumAmbient)(&front) == 6, "slot 14 returns six ambient samples");
    const Vec3* directions = slot<const Vec3* (*)(void*)>(front, kGetAmbientDirections)(&front);
    check(directions[0].x == 1 && directions[1].x == -1 && directions[2].y == 1 && directions[5].z == -1, "slot 15 returns the six cube directions");

    const float color[3] = {0.25f, 0.5f, 0.75f};
    slot<void (*)(void*, const float*)>(front, kSetColor)(&front, color);
    slot<void (*)(void*, float)>(front, kSetAlpha)(&front, 0.5f);
    const ContextBlock& block = rig.front.context().current();
    check(block.color[0] == 0.25f && block.color[2] == 0.75f && block.alpha == 0.5f, "slots 27 and 28 set the modulation");

    LightDesc lights[6] = {};
    for (LightDesc& light : lights) { light.attenuation0 = 1; light.attenuation2 = 0.5f; }
    front.SetLocalLights(6, lights);
    const LightingState& lighting = rig.front.context().current().lighting;
    check(lighting.lightCount == 4 && lighting.lights[0].flags == 5, "slot 18 keeps four lights and derives the attenuation flags");

    StudioRenderConfig config = {};
    config.fullbright = 1;
    front.UpdateConfig(config);
    Vec3 ambient[6] = {}, out = {0, 0, 0};
    front.ComputeLighting(ambient, 0, nullptr, {0, 0, 0}, {0, 0, 1}, out);
    check(out.x == 1 && out.y == 1 && out.z == 1, "slot 37 returns white while fullbright is set");
    StudioRenderConfig back = {};
    front.GetCurrentConfig(back);
    check(std::memcmp(&back, &config, sizeof config) == 0, "slots 8 and 9 keep the configuration");

    int a = 0, b = 0;
    front.ForcedMaterialOverrideByIndex(2, reinterpret_cast<Material*>(&a), false);
    check(rig.front.context().current().overrides.pick(2, &b) == &a, "slot 48 reaches the context");
    front.ResetMaterialOverridesByIndex();
    check(rig.front.context().current().overrides.pick(2, &b) == &b, "slot 49 clears it");

    front.SetRenderMeshCount(9);
    front.SetRenderMesh(7, nullptr, nullptr, Matrix4x4{});
    check(front.QueryInterface("VStudioRender025") == &front && !front.QueryInterface("VStudioRender024"), "QueryInterface answers the stock version only");
    printf("slots: called through the vtable by index\n");
}

// ---------------------------------------------------------------------------------------------------------------
// Decals, shadows and the passes, on a real model

struct Scene {
    ModelFiles files;
    StudioHardwareData hardware{};
    std::vector<uint8_t> header;
};

bool loadScene(const PackLibrary& library, const std::vector<std::string>& paths, FrontRig& rig, Scene* scene) {
    for (const std::string& path : paths) {
        ModelFiles files;
        if (!library.loadModel(path, files) || files.vtx.empty() || files.vvd.empty() || files.mdl.size() < sizeof(MdlHeader)) continue;
        const MdlHeader& header = *reinterpret_cast<const MdlHeader*>(files.mdl.data());
        if (header.numBones < 1 || header.numBones > 128 || header.numTextures < 1) continue;
        scene->files = std::move(files);
        scene->header = scene->files.mdl;
        rig.files.files[scene->header.data()] = &scene->files;
        if (rig.front.LoadModel(scene->header.data(), const_cast<uint8_t*>(scene->files.vtx.data()), &scene->hardware)) return true;
        rig.files.files.erase(scene->header.data());
    }
    return false;
}

using Signature = std::vector<std::pair<OpCode, uint64_t>>;

// The operations without the pointers that differ between rigs (materials, geometry): the code and its counts.
Signature signatureOf(const std::vector<Op>& log) {
    Signature signature;
    for (const Op& op : log) signature.emplace_back(op.code, (static_cast<uint64_t>(op.c) << 32) | op.d);
    return signature;
}

std::vector<Op> runDraws(StudioDrawer::Mode mode, unsigned threads, const PackLibrary& library, const std::vector<std::string>& paths, bool decals, bool shadows, size_t* decalMeshes, size_t* shadowOps) {
    FrontRig rig(mode, threads);
    Scene scene;
    std::vector<Op> log;
    if (!loadScene(library, paths, rig, &scene)) return log;
    IStudioRenderGMod& front = rig.front;
    StudioRenderConfig config = {};
    config.maxDecalsPerModel = kDecalLimit;
    front.UpdateConfig(config);
    const int numBones = reinterpret_cast<const MdlHeader*>(scene.header.data())->numBones;
    std::vector<BoneMatrix> bones(static_cast<size_t>(numBones));
    for (BoneMatrix& m : bones) { m = {}; m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f; }

    DecalHandle list = decals ? front.CreateDecalList(&scene.hardware) : nullptr;
    int decalMaterial = 0, shadowMaterial = 0, flashlight = 0, depth = 0;
    if (shadows) {
        Matrix4x4 worldToTexture = {};
        front.AddShadow(reinterpret_cast<Material*>(&shadowMaterial), nullptr, reinterpret_cast<FlashlightState*>(&flashlight), &worldToTexture, reinterpret_cast<Texture*>(&depth));
    }
    DrawModelInfo info = {};
    info.studioHdr = scene.header.data();
    info.hardwareData = &scene.hardware;
    info.decals = list;
    for (int i = 0; i < 6; ++i) info.ambientCube[i] = {0.2f, 0.2f, 0.2f};
    for (int step = 0; step < 6; ++step) {
        if (decals) {
            float ray[24] = {};
            const MdlHeader& mdlHeader = *reinterpret_cast<const MdlHeader*>(scene.header.data());
            ray[0] = (mdlHeader.hullMin.x + mdlHeader.hullMax.x) * 0.5f;
            ray[1] = mdlHeader.hullMin.y - 50.0f;
            ray[2] = (mdlHeader.hullMin.z + mdlHeader.hullMax.z) * 0.5f;
            ray[5] = mdlHeader.hullMax.y - mdlHeader.hullMin.y + 100.0f;
            front.AddDecal(list, scene.header.data(), reinterpret_cast<Matrix3x4*>(bones.data()), ray, {0, 0, 1}, reinterpret_cast<Material*>(&decalMaterial), 8.0f, 0, false, 8, 0.0f, 0.0f);
        }
        front.DrawModel(nullptr, info, reinterpret_cast<Matrix3x4*>(bones.data()), nullptr, nullptr, {0, 0, 0}, 0);
    }
    front.EndFrame();
    rig.render.presentFrame();
    rig.render.executeFrames();
    for (const auto& frame : rig.render.frames) log.insert(log.end(), frame.begin(), frame.end());
    size_t dynamic = 0, shadow = 0;
    for (const Op& op : log) {
        dynamic += op.code == OpCode::Dynamic;
        shadow += op.code == OpCode::Shadow;
    }
    if (decalMeshes) *decalMeshes = dynamic;
    if (shadowOps) *shadowOps = shadow;
    if (list) front.DestroyDecalList(list);
    front.UnloadModel(&scene.hardware);
    return log;
}

void testPasses(const PackLibrary& library, const std::vector<std::string>& paths) {
    size_t decalMeshes = 0, shadowOps = 0, plainDecals = 0, plainShadows = 0;
    const std::vector<Op> plain = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, false, false, &plainDecals, &plainShadows);
    check(!plain.empty(), "the front loads and draws a model through LoadModel and DrawModel");
    check(plainDecals == 0 && plainShadows == 0, "no decal or shadow operations without them");

    const std::vector<Op> withDecals = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, true, false, &decalMeshes, &shadowOps);
    const std::vector<Op> parallelDecals = runDraws(StudioDrawer::Mode::Parallel, 3, library, paths, true, false, nullptr, nullptr);
    printf("decals: %zu dynamic meshes over six draws that each follow one AddDecal\n", decalMeshes);
    check(signatureOf(withDecals) == signatureOf(parallelDecals), "decal operations are the same recorded inline and on workers");
    // Draw k follows k operations and shows the newest five: 1+2+3+4+5+5 meshes when every operation hits the model.
    check(decalMeshes > 0 && decalMeshes <= 20, "decals are drawn, never one added after its draw nor more than the limit");

    size_t shadows = 0, shadowDecals = 0;
    const std::vector<Op> withShadows = runDraws(StudioDrawer::Mode::Inline, 1, library, paths, false, true, &shadowDecals, &shadows);
    const std::vector<Op> parallelShadows = runDraws(StudioDrawer::Mode::Parallel, 3, library, paths, false, true, nullptr, nullptr);
    printf("shadows: %zu shadow state ops over six draws with one caster\n", shadows);
    check(shadows == 12, "each draw opens and closes one shadow pass");
    check(signatureOf(withShadows) == signatureOf(parallelShadows), "shadow passes are the same recorded inline and on workers");
    check(withShadows.size() > plain.size(), "the shadow pass draws the model again");
}

void testEyes() {
    MdlEyeball eyeball = {};
    eyeball.radius = 0.5f;
    eyeball.irisScale = 1.0f;
    eyeball.up = {0, 0, 1};
    eyeball.forward = {1, 0, 0};
    BoneMatrix bone = {};
    bone.m[0][0] = bone.m[1][1] = bone.m[2][2] = 1.0f;
    StudioRenderConfig config = {};
    config.eyeSize = 1.0f;
    const EyeShaderParams params = computeEyeParams(eyeball, bone, {100, 0, 0}, config);
    check(std::isfinite(params.irisU[0]) && std::isfinite(params.irisV[3]) && std::isfinite(params.origin[0]), "eye parameters are finite for a plain eyeball");
    check(std::fabs(params.irisU[1]) > 0.0f || std::fabs(params.irisU[2]) > 0.0f, "the iris plane has an extent across the view direction");
    printf("eyes: parameters computed\n");
}

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];

    testStockVtable(gameDirectory);
    testLighting();
    testSlots();
    testEyes();

    PackLibrary library;
    if (library.mount(defaultPacks(gameDirectory)) == 0) {
        printf("FAIL no packs: the game is not installed here\n");
        return 1;
    }
    std::vector<std::string> paths = library.modelPaths();
    std::vector<std::string> candidates;
    for (size_t i = 0; i < paths.size() && candidates.size() < 60; i += std::max<size_t>(1, paths.size() / 180)) candidates.push_back(paths[i]);
    testPasses(library, candidates);

    printf("%d checks, %s\n", checks, failures ? "FAILED" : "all front checks hold");
    return failures ? 1 : 0;
}
