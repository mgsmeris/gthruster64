// The eye glint (eye_glint.h) against the stock functions: the gamma tables the mathlib builds (0x180065C10), the list of
// glints of one eye (0x180024610) with the eye record the stock eye function (0x1800250A0) fills, and the regenerator
// (0x180023AA0) drawing into a BGRA8888 image through a fake VTF texture, pixel for pixel. The lights, the eyes and the camera
// are random; stock gets the structures the engine would hand it.
//
//   eyeglinttest.exe [--game <Garry's Mod folder>] [--no-game]
//
// Exit code 0 when every check holds, 1 when one fails. Without the stock DLL of the build the addresses were read from nothing is
// compared: the run says SKIPPED and returns 3, or 0 when --no-game says the game may be missing.
#include "eye_glint.h"
#include "sr_fake_a2.h"
#include "stock_dll.h"
#include "vec_math.h"

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

using namespace sr;

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        printf("  FAIL %s\n", what);
    }
}

constexpr size_t kContextBytes = 0x400, kRenderBytes = 0x1000, kRecordBytes = 0x80;
constexpr size_t kLightCountOffset = 0x238, kLightsOffset = 0xD8, kTargetOffset = 0x3C, kBonesOffset = 0xE8, kContextOffset = 8;
constexpr size_t kRecordOriginOffset = 0x38, kRecordForwardOffset = 0x44;
constexpr size_t kRenderWidthOffset = 0x990, kRenderHeightOffset = 0x992;

struct Random {
    std::mt19937 engine{23};
    float real(float low, float high) { return low + (high - low) * static_cast<float>(engine() % 100001) / 100000.0f; }
    int integer(int count) { return static_cast<int>(engine() % static_cast<uint32_t>(count)); }
    Vec3 vector(float extent) { return {real(-extent, extent), real(-extent, extent), real(-extent, extent)}; }
    Vec3 unit() {
        Vec3 v = vector(1.0f);
        float c[3] = {v.x, v.y, v.z};
        normalizeLikeStock(c);
        return {c[0], c[1], c[2]};
    }
};

// A random local light of any type, with the attenuation flags and range of the SDK's lights.
LightDesc randomLight(Random& random) {
    LightDesc light = {};
    light.type = random.integer(4);
    light.color = {random.real(0, 2), random.real(0, 2), random.real(0, 2)};
    light.position = random.vector(30.0f);
    light.direction = random.unit();
    light.range = random.integer(3) == 0 ? random.real(5, 80) : 0.0f;
    light.falloff = random.real(0.5f, 2);
    light.attenuation0 = random.real(0.1f, 2);
    light.attenuation1 = random.real(0, 0.05f);
    light.attenuation2 = random.real(0, 0.002f);
    light.thetaDot = random.real(0.5f, 1);
    light.phiDot = random.real(-0.5f, 0.5f);
    light.flags = static_cast<uint32_t>(random.integer(8));
    return light;
}

// The mathlib's tables in the stock DLL, built with the texture gamma under test.
void testGamma(const StockStudioRender& stock) {
    using BuildGammaTable = void (*)(float, float, float, int);
    const BuildGammaTable build = stock.function<BuildGammaTable>(0x180065C10);
    const float* stockLinear = stock.function<const float*>(0x1807F4BB0);
    const int* stockChannel = stock.function<const int*>(0x1807F4FB0);
    for (const float gammaValue : {2.2f, 1.0f, 1.8f, 2.5f}) {
        build(2.2f, gammaValue, 0.0f, 2);
        GlintGamma ours;
        buildGlintGamma(gammaValue, &ours);
        // Stock builds the first table with a vectorised powf that is a unit in the last place off for a few entries.
        size_t oneUlp = 0, differ = 0;
        for (int i = 0; i < 256; ++i) {
            int32_t mine, theirs;
            std::memcpy(&mine, &ours.toLinear[i], sizeof mine);
            std::memcpy(&theirs, &stockLinear[i], sizeof theirs);
            oneUlp += mine != theirs;
            differ += std::abs(mine - theirs) > 1;
        }
        for (int i = 0; i < 1024; ++i) differ += ours.fromLinear[i] != stockChannel[i];
        printf("glint gamma %.1f: 1280 table entries, %zu a unit in the last place off, %zu further apart\n", gammaValue, oneUlp, differ);
        check(differ == 0, "the gamma tables match the stock tables within a unit in the last place");
    }
    build(2.2f, kDefaultTextureGamma, 0.0f, 2);
}

// Stock is handed pointers into the case, so it stays where it was made.
struct StockEyeCase {
    StockEyeCase() = default;
    StockEyeCase(const StockEyeCase&) = delete;
    StockEyeCase& operator=(const StockEyeCase&) = delete;

    MdlEyeball eyeball;
    BoneMatrix bones[2];
    StudioRenderConfig config;
    Vec3 target;
    ViewState view;
    LightDesc lights[kMaxLocalLights];
    int lightCount;

    std::vector<uint8_t> context, render, record, regenerator;
    float right[3], up[3], origin[3];
};

// `c` comes zeroed.
void makeCase(Random& random, const StockStudioRender& stock, StockEyeCase& c) {
    c.eyeball.bone = 1;
    c.eyeball.org = random.vector(2.0f);
    c.eyeball.zOffset = random.real(-0.3f, 0.3f);
    c.eyeball.radius = random.real(0.3f, 0.8f);
    c.eyeball.irisScale = random.real(0.5f, 1.5f);
    c.eyeball.up = {0, 0, 1};
    c.eyeball.forward = {1, 0, 0};
    for (BoneMatrix& bone : c.bones) {
        const Vec3 forward = random.unit();
        const Vec3 side = random.unit();
        for (int row = 0; row < 3; ++row) bone.m[row][3] = random.real(-20, 20);
        bone.m[0][0] = forward.x; bone.m[1][0] = forward.y; bone.m[2][0] = forward.z;
        bone.m[0][1] = side.x;    bone.m[1][1] = side.y;    bone.m[2][1] = side.z;
        bone.m[0][2] = 0;         bone.m[1][2] = 0;         bone.m[2][2] = 1;
    }
    c.config.eyeSize = random.real(0, 0.5f);
    c.config.flags = random.integer(3) == 0 ? 0u : 1u;
    c.target = random.vector(100.0f);
    c.view.origin = random.vector(60.0f);
    c.view.right = random.unit();
    c.view.up = random.unit();
    c.lightCount = random.integer(kMaxLocalLights + 1);
    for (int i = 0; i < c.lightCount; ++i) c.lights[i] = randomLight(random);

    c.context.assign(kContextBytes, 0);
    std::memcpy(c.context.data(), &c.config, sizeof c.config);
    std::memcpy(c.context.data() + kTargetOffset, &c.target, sizeof c.target);
    const int32_t lightCount = c.lightCount;
    std::memcpy(c.context.data() + kLightCountOffset, &lightCount, sizeof lightCount);
    std::memcpy(c.context.data() + kLightsOffset, c.lights, sizeof(LightDesc) * static_cast<size_t>(c.lightCount));

    c.render.assign(kRenderBytes, 0);
    const void* contextPointer = c.context.data();
    const void* bonePointer = c.bones;
    std::memcpy(c.render.data() + kContextOffset, &contextPointer, sizeof contextPointer);
    std::memcpy(c.render.data() + kBonesOffset, &bonePointer, sizeof bonePointer);

    // The eye record as stock's own eye function fills it, then the eyeball pointer the draw puts in front.
    using StockEye = void (*)(void*, const void*, void*);
    c.record.assign(kRecordBytes, 0);
    stock.function<StockEye>(0x1800250A0)(c.render.data(), &c.eyeball, c.record.data());
    const void* eyeballPointer = &c.eyeball;
    std::memcpy(c.record.data(), &eyeballPointer, sizeof eyeballPointer);

    std::memcpy(c.right, &c.view.right, sizeof c.right);
    std::memcpy(c.up, &c.view.up, sizeof c.up);
    std::memcpy(c.origin, &c.view.origin, sizeof c.origin);
}

void testList(const StockStudioRender& stock) {
    using StockList = int (*)(void*, void*, int, void*, const float*, const float*, const float*);
    const StockList stockList = stock.function<StockList>(0x180024610);
    Random random;
    constexpr int kCases = 20000;
    size_t frameDiffer = 0, listDiffer = 0, withGlints = 0, glints = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        StockEyeCase c{};
        makeCase(random, stock, c);
        const EyeFrame frame = computeEyeFrame(c.eyeball, c.bones[1], c.target, c.config);
        frameDiffer += std::memcmp(c.record.data() + kRecordOriginOffset, &frame.origin, sizeof frame.origin) != 0 ||
                       std::memcmp(c.record.data() + kRecordForwardOffset, &frame.forward, sizeof frame.forward) != 0;

        GlintDot theirs[kMaxGlints] = {}, ours[kMaxGlints] = {};
        const int maxCount = trial % 4 == 0 ? 1 + random.integer(3) : kMaxGlints;
        const int theirCount = stockList(c.render.data(), theirs, maxCount, c.record.data(), c.right, c.up, c.origin);
        const int ourCount = buildGlintList(frame, c.eyeball.radius, c.view, c.lights, c.lightCount, ours, maxCount);
        listDiffer += theirCount != ourCount || std::memcmp(theirs, ours, sizeof(GlintDot) * static_cast<size_t>(theirCount)) != 0;
        withGlints += theirCount > 0;
        glints += static_cast<size_t>(theirCount);
    }
    printf("glint list: %d random eyes, %zu with glints (%zu in all); eye frame %zu differ, list %zu differ from the stock function\n", kCases, withGlints, glints, frameDiffer, listDiffer);
    check(frameDiffer == 0, "the eye origin and forward vector match the stock eye record");
    check(listDiffer == 0 && withGlints > 1000, "the glint list matches the stock list");
}

// The VTF texture the regenerator is handed: 32x32 BGRA8888. Stock asks for the width and height (slots 14 and 15), the row size
// and the image format (18 and 20), the image size (33) and the image data (38).
struct FakeVtf {
    const void* const* vtable;
    std::vector<uint8_t> bits = std::vector<uint8_t>(static_cast<size_t>(kGlintTextureSize) * kGlintTextureSize * 4, 0xA5);
};
constexpr int kFormatBgra8888 = 12;
int __fastcall vtfWidth(void*) { return kGlintTextureSize; }
int __fastcall vtfHeight(void*) { return kGlintTextureSize; }
int __fastcall vtfRowBytes(void*, int) { return kGlintTextureSize * 4; }
int __fastcall vtfFormat(void*) { return kFormatBgra8888; }
int __fastcall vtfSize(void*, int) { return kGlintTextureSize * kGlintTextureSize * 4; }
uint8_t* __fastcall vtfData(FakeVtf* self, int, int, int, int, int, int) { return self->bits.data(); }
const void* const* fakeVtfTable() {
    static const void* table[40] = {};
    table[14] = reinterpret_cast<const void*>(&vtfWidth);
    table[15] = reinterpret_cast<const void*>(&vtfHeight);
    table[18] = reinterpret_cast<const void*>(&vtfRowBytes);
    table[20] = reinterpret_cast<const void*>(&vtfFormat);
    table[33] = reinterpret_cast<const void*>(&vtfSize);
    table[38] = reinterpret_cast<const void*>(&vtfData);
    return table;
}

void testRegenerator(const StockStudioRender& stock) {
    using StockRegenerate = void (*)(void*, void*, void*, void*);
    const StockRegenerate regenerate = stock.function<StockRegenerate>(0x180023AA0);
    GlintGamma gamma;
    buildGlintGamma(kDefaultTextureGamma, &gamma);
    Random random;
    constexpr int kCases = 5000;
    size_t differ = 0, lit = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        StockEyeCase c{};
        makeCase(random, stock, c);
        const void* renderPointer = c.render.data();
        const void* recordPointer = c.record.data();
        const void* rightPointer = c.right;
        const void* upPointer = c.up;
        const void* originPointer = c.origin;
        c.regenerator.assign(0x30, 0);
        std::memcpy(c.regenerator.data() + 0x08, &recordPointer, sizeof recordPointer);
        std::memcpy(c.regenerator.data() + 0x10, &rightPointer, sizeof rightPointer);
        std::memcpy(c.regenerator.data() + 0x18, &upPointer, sizeof upPointer);
        std::memcpy(c.regenerator.data() + 0x20, &originPointer, sizeof originPointer);
        std::memcpy(c.regenerator.data() + 0x28, &renderPointer, sizeof renderPointer);

        FakeVtf image;
        image.vtable = fakeVtfTable();
        regenerate(c.regenerator.data(), nullptr, &image, nullptr);

        const EyeFrame frame = computeEyeFrame(c.eyeball, c.bones[1], c.target, c.config);
        GlintDot dots[kMaxGlints];
        const int count = buildGlintList(frame, c.eyeball.radius, c.view, c.lights, c.lightCount, dots, kMaxGlints);
        std::vector<uint8_t> ours(image.bits.size(), 0xA5);
        renderGlints({ours.data(), kGlintTextureSize, kGlintTextureSize, kGlintTextureSize * 4}, gamma, dots, count);
        differ += ours != image.bits;
        lit += count > 0;
    }
    printf("glint regenerator: %d random eyes (%zu with glints), %zu images differ from the stock regenerator\n", kCases, lit, differ);
    check(differ == 0 && lit > 500, "the glint images match the stock regenerator pixel for pixel");
}

// ---------------------------------------------------------------------------------------------------------------
// The stock eye's use of the glint (0x180024ED0, called by the mesh loop with the eye record, the `$glint` variable and the
// camera's right, up and origin): which texture `$glint` is set to, and what the texture holds when it is set. The material system
// is a set of fakes behind the globals of the DLL: the render context, the hardware configuration, the two console variables,
// the procedural texture (whose Download runs stock's own regenerator on a fake VTF) and a dynamic mesh that keeps the quads the
// render target path writes. Our side is EyeGlint::prepare on the same eye, lights and camera.

constexpr uint64_t kStockGlintForEye = 0x180024ED0;
constexpr uint64_t kGlobalMaterialSystem = 0x1807F8928, kGlobalHardwareConfig = 0x1807F8940, kGlobalProceduralTexture = 0x1800AC220;
constexpr uint64_t kGlobalProceduralCvar = 0x1800AC268, kGlobalAlwaysDrawCvar = 0x1800AC2E8, kRegeneratorObject = 0x1800A8310;
constexpr size_t kRenderTargetOffset = 0x978, kBlackOffset = 0x980, kMaterialOffset = 0x988;
constexpr size_t kCvarValueOffset = 0x58, kCvarStringOffset = 0x78, kConfigThresholdOffset = 0x10;
constexpr size_t kContextSlots = 176, kMeshSlots = 32;

struct FakeObject {
    const void* const* vtable;
};

// What the fakes record of one call of the stock function.
struct StockRun {
    float pixelWidth = 0.0f;
    int dxLevel = 98;
    void* bound = nullptr;                   // the texture handed to `$glint`
    int bindings = 0;
    int downloads = 0;
    std::vector<uint8_t> image;              // the pixels the procedural texture held when it was downloaded
    // The dynamic mesh of the render target path.
    int vertexCount = 0, indexCount = 0, draws = 0;
    std::vector<float> position, corner, center, color;
    std::vector<uint16_t> indices;
    int lockedVertices = 0, lockedIndices = 0;
    const StockStudioRender* stock = nullptr;
    void* proceduralRegenerator = nullptr;
} run;

void* __fastcall stubZero(void*) { return nullptr; }
float __fastcall fakePixelWidth(void*, const void*, float) { return run.pixelWidth; }
int __fastcall fakeDxLevel(void*) { return run.dxLevel; }
void* __fastcall fakeBind(void*, void* texture) {
    run.bound = texture;
    ++run.bindings;
    return nullptr;
}
int __fastcall fakeActualSize(void*) { return kGlintTextureSize; }

void __fastcall fakeDownload(void*, void*, int) {
    using StockRegenerate = void (*)(void*, void*, void*, void*);
    FakeVtf image;
    image.vtable = fakeVtfTable();
    run.stock->function<StockRegenerate>(0x180023AA0)(run.proceduralRegenerator, nullptr, &image, nullptr);
    run.image = image.bits;
    ++run.downloads;
}

// A mesh with room for what the render target path writes: positions, three texture coordinate sets and the indices. The strides
// are the ones the stock code advances its cursors by; MeshDesc_t of the SDK x64 compile (docs/studiorender-rewrite.md 9.1).
constexpr size_t kDescBytes = 0x108;                                      // sizeof(MeshDesc_t): the builder's own members follow
constexpr size_t kDescPositionStride = 0, kDescNormalStride = 12, kDescColorStride = 16, kDescTexStride = 24;
constexpr size_t kDescPositionPointer = 0x58, kDescNormalPointer = 0x70, kDescColorPointer = 0x78, kDescTexPointer = 0x88;
constexpr size_t kDescIndexPointer = 0xF0, kDescIndexSize = 0x100;
std::vector<float> meshPosition, meshNormal, meshTex[8];
std::vector<uint32_t> meshColor;
std::vector<uint16_t> meshIndices;

void* __fastcall meshLock(void*, int vertices, int indices, uint8_t* desc) {
    run.lockedVertices = vertices;
    run.lockedIndices = indices;
    std::memset(desc, 0, kDescBytes);
    const auto setInt = [&](size_t offset, int value) { std::memcpy(desc + offset, &value, sizeof value); };
    const auto setPointer = [&](size_t offset, void* pointer) { std::memcpy(desc + offset, &pointer, sizeof pointer); };
    const size_t count = static_cast<size_t>(vertices);
    meshPosition.assign(count * 3, 0.0f);
    meshNormal.assign(count * 3, 0.0f);
    meshColor.assign(count, 0u);
    meshIndices.assign(static_cast<size_t>(indices), 0);
    setInt(kDescPositionStride, 12);
    setInt(kDescNormalStride, 12);
    setInt(kDescColorStride, 4);
    setPointer(kDescPositionPointer, meshPosition.data());
    setPointer(kDescNormalPointer, meshNormal.data());
    setPointer(kDescColorPointer, meshColor.data());
    for (size_t set = 0; set < 8; ++set) {
        const size_t floats = set == 2 ? 3 : 2;
        meshTex[set].assign(count * floats, 0.0f);
        setInt(kDescTexStride + 4 * set, static_cast<int>(4 * floats));
        setPointer(kDescTexPointer + 8 * set, meshTex[set].data());
    }
    setPointer(kDescIndexPointer, meshIndices.data());
    desc[kDescIndexSize] = 1;
    return nullptr;
}

void* __fastcall meshUnlock(void*, int vertices, int indices, void*) {
    run.vertexCount = vertices;
    run.indexCount = indices;
    run.position.assign(meshPosition.begin(), meshPosition.begin() + vertices * 3);
    run.corner.assign(meshTex[0].begin(), meshTex[0].begin() + vertices * 2);
    run.center.assign(meshTex[1].begin(), meshTex[1].begin() + vertices * 2);
    run.color.assign(meshTex[2].begin(), meshTex[2].begin() + vertices * 3);
    run.indices.assign(meshIndices.begin(), meshIndices.begin() + indices);
    return nullptr;
}

void* __fastcall meshDraw(void*, int, int) {
    ++run.draws;
    return nullptr;
}

struct StockMaterialFakes {
    const void* contextTable[kContextSlots];
    const void* systemTable[128];
    const void* hardwareTable[64];
    const void* variableTable[32];
    const void* textureTable[32];
    const void* proceduralTable[32];
    const void* meshTable[kMeshSlots];
    const void* meshSecondTable[kMeshSlots];
    FakeObject context{contextTable}, system{systemTable}, hardware{hardwareTable}, variable{variableTable};
    FakeObject target{textureTable}, black{textureTable}, procedural{proceduralTable};
    struct Mesh {
        const void* const* vtable;
        const void* const* second;                           // the object's second base, whose vtable the stock code calls at +8
    } mesh{meshTable, meshSecondTable};
    uint8_t cvarProcedural[0x100] = {}, cvarAlwaysDraw[0x100] = {};
    int material = 0;

    StockMaterialFakes() {
        for (const void*& slot : contextTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : systemTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : hardwareTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : variableTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : textureTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : proceduralTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : meshTable) slot = reinterpret_cast<const void*>(&stubZero);
        for (const void*& slot : meshSecondTable) slot = reinterpret_cast<const void*>(&stubZero);
        contextTable[75] = reinterpret_cast<const void*>(&fakePixelWidth);           // ComputePixelWidthOfSphere (+0x258)
        hardwareTable[32] = reinterpret_cast<const void*>(&fakeDxLevel);               // GetDXSupportLevel (+0x100)
        variableTable[14] = reinterpret_cast<const void*>(&fakeBind);                  // SetTextureValue (+0x70)
        textureTable[3] = reinterpret_cast<const void*>(&fakeActualSize);              // GetActualWidth (+0x18)
        textureTable[4] = reinterpret_cast<const void*>(&fakeActualSize);              // GetActualHeight (+0x20)
        proceduralTable[13] = reinterpret_cast<const void*>(&fakeDownload);            // Download (+0x68)
        meshTable[18] = reinterpret_cast<const void*>(&meshLock);                      // LockMesh (+0x90)
        meshTable[21] = reinterpret_cast<const void*>(&meshUnlock);                    // UnlockMesh (+0xA8)
        meshTable[13] = reinterpret_cast<const void*>(&meshDraw);                      // Draw (+0x68)
        meshTable[11] = reinterpret_cast<const void*>(&stubZero);                      // SetPrimitiveType (+0x58)
    }
};

StockMaterialFakes* currentFakes = nullptr;
void* __fastcall fakeRenderContext(void*) { return &currentFakes->context; }
void* __fastcall fakeDynamicMesh(void*) { return &currentFakes->mesh; }

// Points the DLL's globals at the fakes for the life of the object.
class StockGlintEnvironment {
public:
    StockGlintEnvironment(const StockStudioRender& stock, StockMaterialFakes* fakes) : stock_(stock), fakes_(fakes) {
        currentFakes = fakes;
        fakes->contextTable[54] = reinterpret_cast<const void*>(&fakeDynamicMesh);     // GetDynamicMesh (+0x1B0)
        fakes->systemTable[98] = reinterpret_cast<const void*>(&fakeRenderContext);    // GetRenderContext (+0x310)
        run.stock = &stock;
        run.proceduralRegenerator = stock.function<void*>(kRegeneratorObject);
        swap(kGlobalMaterialSystem, &fakes->system);
        swap(kGlobalHardwareConfig, &fakes->hardware);
        swap(kGlobalProceduralTexture, &fakes->procedural);
        swap(kGlobalProceduralCvar, fakes->cvarProcedural);
        swap(kGlobalAlwaysDrawCvar, fakes->cvarAlwaysDraw);
    }
    ~StockGlintEnvironment() {
        for (size_t i = saved_.size(); i-- > 0;) *stock_.function<void**>(saved_[i].first) = saved_[i].second;
        currentFakes = nullptr;
    }
    StockGlintEnvironment(const StockGlintEnvironment&) = delete;
    StockGlintEnvironment& operator=(const StockGlintEnvironment&) = delete;

private:
    void swap(uint64_t address, void* replacement) {
        void** variable = stock_.function<void**>(address);
        saved_.emplace_back(address, *variable);
        *variable = replacement;
    }
    const StockStudioRender& stock_;
    StockMaterialFakes* fakes_;
    std::vector<std::pair<uint64_t, void*>> saved_;
};

void setCvar(uint8_t* parent, int value) {
    std::memset(parent, 0, 0x100);
    std::memcpy(parent + kCvarValueOffset, &value, sizeof value);
}

// A front that only answers the eye's pixel width and hands out memory.
class GlintTestFront final : public RenderFront {
public:
    OrderedSlot reserveOrdered() override { return 0; }
    BindToken prepareBind(void*, void*, bool) override { return {}; }
    float pixelWidthOfSphere(const float*, float) override { return run.pixelWidth; }
    SubStream* openSubStream(OrderedSlot) override { return nullptr; }
    void closeSubStream(SubStream*) override {}
    void* allocFrameData(size_t bytes, size_t alignment) override {
        memory_.emplace_back(std::make_unique<uint8_t[]>(bytes + alignment));
        const uintptr_t raw = reinterpret_cast<uintptr_t>(memory_.back().get());
        return reinterpret_cast<void*>((raw + alignment - 1) & ~(alignment - 1));
    }
    uint64_t recordingFrame() const override { return 1; }
    uint64_t completedFrame() const override { return 0; }
    void release() { memory_.clear(); }

private:
    std::vector<std::unique_ptr<uint8_t[]>> memory_;
};

enum class Bound { Nothing, Black, Procedural, Target };

void testStockEyeGlint(const StockStudioRender& stock) {
    using StockGlint = void (*)(void*, void*, void*, const void*, const void*, const void*);
    const StockGlint stockGlint = stock.function<StockGlint>(kStockGlintForEye);

    auto fakes = std::make_unique<StockMaterialFakes>();
    StockGlintEnvironment environment(stock, fakes.get());
    fake::FakeTextureService textures;
    textures.addExisting("vgui/black");
    EyeGlint glint(textures);
    glint.create();
    GlintTestFront front;

    Random random;
    constexpr int kCases = 6000;
    size_t kinds[4] = {}, imageDiffer = 0, kindDiffer = 0, quadDiffer = 0, bindingsWrong = 0, targets = 0, procedurals = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        StockEyeCase c{};
        makeCase(random, stock, c);
        const bool alwaysDraw = random.integer(4) == 0;
        const bool procedural = random.integer(3) == 0;
        const bool targetHardware = random.integer(5) != 0;
        c.config.eyeGlintPixelWidthLodThreshold = random.real(1.0f, 60.0f);
        std::memcpy(c.context.data(), &c.config, sizeof c.config);
        run = {};
        run.stock = &stock;
        run.proceduralRegenerator = stock.function<void*>(kRegeneratorObject);
        run.pixelWidth = random.integer(40) == 0 ? std::numeric_limits<float>::quiet_NaN() : random.real(0.0f, 80.0f);
        run.dxLevel = targetHardware ? 98 : 80;
        setCvar(fakes->cvarAlwaysDraw, alwaysDraw ? 1 : 0);
        setCvar(fakes->cvarProcedural, procedural ? 1 : 0);
        void* const targetObject = &fakes->target;
        void* const blackObject = &fakes->black;
        const uint64_t materialObject = reinterpret_cast<uint64_t>(&fakes->material);
        std::memcpy(c.render.data() + kRenderTargetOffset, &targetObject, sizeof targetObject);
        std::memcpy(c.render.data() + kBlackOffset, &blackObject, sizeof blackObject);
        std::memcpy(c.render.data() + kMaterialOffset, &materialObject, sizeof materialObject);

        stockGlint(c.render.data(), c.record.data(), &fakes->variable, c.right, c.up, c.origin);

        Bound stockBound = Bound::Nothing;
        if (run.bound == blackObject) stockBound = Bound::Black;
        else if (run.bound == &fakes->procedural) stockBound = Bound::Procedural;
        else if (run.bound == targetObject) stockBound = Bound::Target;
        ++kinds[static_cast<int>(stockBound)];
        bindingsWrong += run.bindings != 1;

        const EyeFrame frame = computeEyeFrame(c.eyeball, c.bones[1], c.target, c.config);
        GlintJob job;
        job.eye = frame;
        job.eyeRadius = c.eyeball.radius;
        job.view = c.view;
        job.lightCount = c.lightCount;
        std::memcpy(job.lights, c.lights, sizeof(LightDesc) * static_cast<size_t>(c.lightCount));
        textures.glintTarget = targetHardware;
        const EyeGlintDraw ours = glint.prepare(job, front, {alwaysDraw, procedural, c.config.eyeGlintPixelWidthLodThreshold});

        Bound ourBound = Bound::Nothing;
        if (ours.texture == glint.blackTexture()) ourBound = Bound::Black;
        else if (ours.texture == glint.proceduralTexture()) ourBound = Bound::Procedural;
        else if (ours.texture == glint.renderTarget()) ourBound = Bound::Target;
        if (ourBound != stockBound) {
            ++kindDiffer;
            continue;
        }
        if (stockBound == Bound::Procedural) {
            ++procedurals;
            imageDiffer += run.downloads != 1 || !ours.image || ours.vertices || std::memcmp(ours.image, run.image.data(), kGlintImageBytes) != 0;
        } else if (stockBound == Bound::Target) {
            ++targets;
            bool same = run.downloads == 0 && run.draws == 1 && ours.vertices && !ours.image && run.vertexCount == static_cast<int>(ours.quadCount) * kGlintVerticesPerQuad &&
                        run.indexCount == static_cast<int>(ours.quadCount) * kGlintIndicesPerQuad;
            for (int v = 0; same && v < run.vertexCount; ++v) {
                const GlintVertex& ourVertex = ours.vertices[v];
                same = std::memcmp(&run.position[static_cast<size_t>(v) * 3], ourVertex.position, sizeof ourVertex.position) == 0 &&
                       std::memcmp(&run.corner[static_cast<size_t>(v) * 2], ourVertex.corner, sizeof ourVertex.corner) == 0 &&
                       std::memcmp(&run.center[static_cast<size_t>(v) * 2], ourVertex.center, sizeof ourVertex.center) == 0 &&
                       std::memcmp(&run.color[static_cast<size_t>(v) * 3], ourVertex.color, sizeof ourVertex.color) == 0;
            }
            static const uint16_t kQuadIndices[kGlintIndicesPerQuad] = {0, 1, 2, 0, 2, 3};
            for (int i = 0; same && i < run.indexCount; ++i)
                same = run.indices[static_cast<size_t>(i)] == kQuadIndices[i % kGlintIndicesPerQuad] + kGlintVerticesPerQuad * (i / kGlintIndicesPerQuad);
            quadDiffer += !same;
        } else {
            quadDiffer += run.downloads != 0 || run.draws != 0 || ours.image || ours.vertices;
        }
        front.release();
    }
    printf("glint binding: %d random eyes against stock 0x180024ED0: bound black %zu, procedural %zu, render target %zu, nothing %zu; %zu bound another texture, %zu procedural images differ, %zu render target quads differ, %zu bound not exactly once\n",
           kCases, kinds[1], kinds[2], kinds[3], kinds[0], kindDiffer, imageDiffer, quadDiffer, bindingsWrong);
    check(kinds[1] > 300 && kinds[2] > 300 && kinds[3] > 300, "the random eyes reach the black, the procedural and the render target branches");
    check(kinds[0] == 0 && bindingsWrong == 0, "stock binds exactly one texture to `$glint` per eye");
    check(kindDiffer == 0, "the texture `$glint` gets (black, procedural or render target) equals stock's for every eye");
    check(imageDiffer == 0 && procedurals > 300, "the procedural image downloaded for an eye equals stock's");
    check(quadDiffer == 0 && targets > 300, "the render target quads (positions, corners, centres, colours, indices) equal stock's");
}
}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    bool gameMayBeMissing = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--game" && i + 1 < argc) gameDirectory = argv[++i];
        else if (argument == "--no-game") gameMayBeMissing = true;
    }
    StockStudioRender stock;
    std::string error;
    if (!stock.load(gameDirectory, &error)) {
        // Every check here is a comparison with the stock DLL: without it nothing was tested, which is not a pass.
        printf("SKIPPED the glint comparisons: the stock studiorender.dll is not available (%s)\n", error.c_str());
        return gameMayBeMissing ? 0 : kExitComparisonSkipped;
    }
    testGamma(stock);
    testList(stock);
    testRegenerator(stock);
    testStockEyeGlint(stock);
    printf(failures ? "%d glint checks failed\n" : "all glint checks hold\n", failures);
    return failures ? 1 : 0;
}




