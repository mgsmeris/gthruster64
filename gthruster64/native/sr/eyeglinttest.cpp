// The eye glint (eye_glint.h) against the stock functions: the gamma tables the mathlib builds (0x180065C10), the list of
// glints of one eye (0x180024610) with the eye record the stock eye function (0x1800250A0) fills, and the regenerator
// (0x180023AA0) drawing into a BGRA8888 image through a fake VTF texture, pixel for pixel. The lights, the eyes and the camera
// are random; stock gets the structures the engine would hand it.
#include "eye_glint.h"
#include "stock_dll.h"
#include "vec_math.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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

struct StockEyeCase {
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

StockEyeCase makeCase(Random& random, const StockStudioRender& stock) {
    StockEyeCase c = {};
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
    return c;
}

void testList(const StockStudioRender& stock) {
    using StockList = int (*)(void*, void*, int, void*, const float*, const float*, const float*);
    const StockList stockList = stock.function<StockList>(0x180024610);
    Random random;
    constexpr int kCases = 20000;
    size_t frameDiffer = 0, listDiffer = 0, withGlints = 0, glints = 0;
    for (int trial = 0; trial < kCases; ++trial) {
        StockEyeCase c = makeCase(random, stock);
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
        StockEyeCase c = makeCase(random, stock);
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

}   // namespace

int main(int argc, char** argv) {
    std::string gameDirectory = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod";
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--game" && i + 1 < argc) gameDirectory = argv[++i];
    StockStudioRender stock;
    std::string error;
    if (!stock.load(gameDirectory, &error)) {
        printf("stock: not available (%s), the glint comparisons are skipped\n", error.c_str());
        return 0;
    }
    testGamma(stock);
    testList(stock);
    testRegenerator(stock);
    printf(failures ? "%d glint checks failed\n" : "all glint checks hold\n", failures);
    return failures ? 1 : 0;
}




