// Offline test of lightblocks.h with the installed engine.dll, which is mapped but not started.
//
// The engine's three functions and the rewrites add the same lights and styles to the same blocks: every number of the four
// images must come out with the same bits (any NaN counts as any other), and the texels behind a block must stay as they were.
// Surfaces from one texel to the largest block, with lightmap axes at any angle; lights with NaNs, infinities, a reach of
// nothing, directly on a texel, spot lights of every kind, changing styles. Then the patches, and taking them back.
// "bench" times both.
#include "lightblocks.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <vector>

namespace
{
using lightmarks::At;

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;
constexpr size_t BlockFloats = lightblocks::BlockBytes / sizeof(float);
constexpr int MostTexels = 0x4000, LightBytes = 0x48;

using Random = std::mt19937;
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }
void AnyDirection(Random& random, float* to)
{
    float length;
    do
    {
        for (int axis = 0; axis < 3; axis++) to[axis] = Between(random, -1.0f, 1.0f);
        length = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    } while (length < 0.1f);
    for (int axis = 0; axis < 3; axis++) to[axis] /= length;
}

// A world of one surface.
struct Scene
{
    alignas(8) char world[0x200] = {}, surface[lightmarks::surface::Size] = {}, record[lightmarks::lighting::Size] = {}, texinfo[lightmarks::texinfo::Size] = {};
    float plane[5] = {}, bumps[9] = {}, blockStart[3] = {};
    char light[LightBytes] = {};
    float origin[3] = {}, distanceSquared = 0.0f, radiusSquared = 0.0f;
    int width = 0, height = 0;

    Scene(Random& random, int widthWanted, int heightWanted) : width(widthWanted), height(heightWanted)
    {
        namespace lm = lightmarks;
        AnyDirection(random, plane);
        plane[3] = Between(random, -4000.0f, 4000.0f);
        for (int i = 0; i < 3; i++)
        {
            AnyDirection(random, bumps + 3 * i);
            blockStart[i] = Between(random, -4000.0f, 4000.0f);
        }
        const float unitsPerTexel = random() % 2 ? 16.0f : Between(random, 1.0f, 128.0f);
        for (int axis = 0; axis < 2; axis++)
        {
            float* const vector = &At<float>(texinfo, lm::texinfo::LightmapVectors) + 4 * axis;
            AnyDirection(random, vector);
            for (int i = 0; i < 3; i++) vector[i] /= unitsPerTexel;
            vector[3] = Between(random, -100.0f, 100.0f);
        }
        At<float>(texinfo, lm::texinfo::LuxelsPerUnit) = 1.0f / unitsPerTexel;
        At<float>(texinfo, lightblocks::UnitsPerLuxel) = unitsPerTexel;
        At<const float*>(surface, lm::surface::Plane) = plane;
        for (int axis = 0; axis < 2; axis++) At<int16_t>(record, lm::lighting::Minimum + 2 * axis) = static_cast<int16_t>(random() % 200) - 100;
        At<int16_t>(record, lm::lighting::Extent) = static_cast<int16_t>(width - 1);
        At<int16_t>(record, lm::lighting::Extent + 2) = static_cast<int16_t>(height - 1);
        At<int>(world, lm::world::TexinfoCount) = 1;
        At<char*>(world, lm::world::Texinfos) = texinfo;
        At<char*>(world, lm::world::Surfaces) = surface;
        At<char*>(world, lm::world::Lighting) = record;
        AddLight(random);
    }
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    void AddLight(Random& random)
    {
        for (int i = 0; i < 3; i++) At<uint8_t>(light, lightblocks::LightColour + i) = static_cast<uint8_t>(random());
        At<int8_t>(light, lightblocks::LightExponent) = static_cast<int8_t>(random() % 11) - 5;
        At<float>(light, lightblocks::LightLeast) = random() % 2 ? 0.0f : Between(random, 0.0f, 5.0f);
        constexpr int Styles[] = { 0, 0, 0, 5, 127, 128, -1 };
        At<int>(light, lightblocks::LightStyle) = Styles[random() % std::size(Styles)];
        constexpr float Angles[] = { 0.0f, 0.0f, 45.0f, 180.0f, 270.0f, -10.0f, std::numeric_limits<float>::quiet_NaN() };
        At<float>(light, lightblocks::LightOuterAngle) = Angles[random() % std::size(Angles)];
        float* const direction = &At<float>(light, lightblocks::LightDirection);
        AnyDirection(random, direction);
        if (random() % 3 == 0) direction[random() % 3] *= 2.0f;
        for (float& at : origin) at = Between(random, -3000.0f, 3000.0f);
        const float radius = Between(random, 30.0f, 6000.0f), distance = Between(random, -15.0f, radius);
        radiusSquared = radius * radius;
        distanceSquared = distance * distance;
        constexpr float NaN = std::numeric_limits<float>::quiet_NaN(), Infinite = std::numeric_limits<float>::infinity();
        switch (random() % 24)
        {
        case 0: origin[random() % 3] = NaN; break;
        case 1: origin[random() % 3] = Infinite; break;
        case 2: radiusSquared = Infinite; break;
        case 3: radiusSquared = NaN; break;
        case 4: distanceSquared = NaN; break;
        case 5: radiusSquared = distanceSquared = 0.0f; break;
        case 6: At<float>(light, lightblocks::LightLeast) = NaN; break;
        case 7: PutOnTexel(random); break;
        default: break;
        }
    }
    // Exactly on a texel of an even surface, where the engine leaves out the division.
    void PutOnTexel(Random& random)
    {
        namespace lm = lightmarks;
        for (int axis = 0; axis < 2; axis++)
        {
            float* const vector = &At<float>(texinfo, lm::texinfo::LightmapVectors) + 4 * axis;
            for (int i = 0; i < 4; i++) vector[i] = i == axis ? 1.0f : 0.0f;
            const int texel = static_cast<int>(random() % static_cast<unsigned>(axis ? height : width));
            origin[axis] = static_cast<float>(At<int16_t>(record, lm::lighting::Minimum + 2 * static_cast<size_t>(axis)) + texel);
        }
        distanceSquared = 0.0f;
    }
};

float* Blocks() { return reinterpret_cast<float*>(g_image + lightblocks::RvaBlocks); }

using Blocklights = std::vector<float>;
Blocklights SaveBlocks() { return { Blocks(), Blocks() + lightblocks::Images * BlockFloats }; }
void LoadBlocks(const Blocklights& from) { memcpy(Blocks(), from.data(), from.size() * sizeof(float)); }

bool SameNumbers(const float* a, const float* b, size_t count)
{
    if (!memcmp(a, b, count * sizeof(float))) return true;
    for (size_t i = 0; i < count; i++)
        if (memcmp(a + i, b + i, sizeof(float)) && !(std::isnan(a[i]) && std::isnan(b[i]))) return false;
    return true;
}

template <class Function> Function* Shipped(const enginepatch::FunctionSite& site) { return reinterpret_cast<Function*>(g_image + site.rva); }

void RunLight(Scene& scene, bool bumped, lightblocks::AddLightFn* light, lightblocks::AddBumpedLightFn* bumpedLight, bool& answer)
{
    At<char*>(reinterpret_cast<char*>(g_image), lightmarks::RvaWorld) = scene.world;
    if (bumped) bumpedLight(scene.light, scene.surface, scene.origin, scene.distanceSquared, scene.radiusSquared, scene.bumps, scene.blockStart);
    else answer = light(scene.light, scene.surface, scene.origin, scene.distanceSquared, scene.radiusSquared);
}

void TestLights(int count, lightblocks::AddLightFn* ours, lightblocks::AddBumpedLightFn* oursBumped)
{
    Random random(11);
    Blocklights before = SaveBlocks();
    for (float& number : before) number = Between(random, 0.0f, 3.0f);
    for (int i = 0; i < 64; i++) before[random() % before.size()] = -0.0f;
    int changed = 0;
    for (int i = 0; i < count; i++)
    {
        const bool largest = i % 200 == 0;
        Scene scene(random, largest ? 128 : 1 + static_cast<int>(random() % 35), largest ? 128 : 1 + static_cast<int>(random() % 35));
        const bool bumped = random() % 2;
        // What a call may touch, and a little behind it.
        const size_t used = std::min<size_t>(static_cast<size_t>(scene.width * scene.height + 64) * 4, BlockFloats);
        const auto restore = [&]
        {
            for (size_t image = 0; image < lightblocks::Images; image++) memcpy(Blocks() + image * BlockFloats, before.data() + image * BlockFloats, used * sizeof(float));
        };
        bool answers[2] = {};
        restore();
        RunLight(scene, bumped, Shipped<lightblocks::AddLightFn>(lightblocks::AddLight), Shipped<lightblocks::AddBumpedLightFn>(lightblocks::AddBumpedLight), answers[0]);
        static Blocklights shipped(lightblocks::Images * BlockFloats);
        for (size_t image = 0; image < lightblocks::Images; image++) memcpy(shipped.data() + image * BlockFloats, Blocks() + image * BlockFloats, used * sizeof(float));
        restore();
        RunLight(scene, bumped, ours, oursBumped, answers[1]);
        bool same = answers[0] == answers[1], touched = false;
        for (size_t image = 0; image < lightblocks::Images; image++)
        {
            same &= SameNumbers(shipped.data() + image * BlockFloats, Blocks() + image * BlockFloats, used);
            touched |= memcmp(shipped.data() + image * BlockFloats, before.data() + image * BlockFloats, used * sizeof(float)) != 0;
        }
        changed += touched;
        if (same) continue;
        std::printf("  light %d, %d x %d, bumped %d\n", i, scene.width, scene.height, bumped);
        Check(false, "a light adds the same as the engine's");
        return;
    }
    std::printf("  %d lights, %d of them reached their surface\n", count, changed);
    Check(changed > count / 8 && changed < count, "lights that reach a surface and lights that do not");
}

void TestStyles(int count, lightblocks::AddStyleFn* ours)
{
    Random random(12);
    std::vector<uint8_t> samples(static_cast<size_t>(MostTexels) * lightblocks::Images * 4);
    for (uint8_t& byte : samples) byte = static_cast<uint8_t>(random());
    Blocklights before = SaveBlocks();
    for (float& number : before) number = Between(random, 0.0f, 3.0f);
    for (int i = 0; i < count; i++)
    {
        const int texels = i % 50 == 0 ? MostTexels : static_cast<int>(random() % 1200);
        const float scale = Between(random, 0.0f, 2.0f);
        LoadBlocks(before);
        Shipped<lightblocks::AddStyleFn>(lightblocks::AddStyle)(samples.data(), texels, scale);
        const Blocklights shipped = SaveBlocks();
        LoadBlocks(before);
        ours(samples.data(), texels, scale);
        if (SameNumbers(shipped.data(), Blocks(), shipped.size())) continue;
        Check(false, "a style adds the same as the engine's");
        return;
    }
}

// The rewrites as the game reaches them, and the engine's own code afterwards.
void TestPatches()
{
    const std::vector<unsigned char> code(g_image + lightblocks::AddStyle.rva, g_image + lightblocks::AddBumpedLight.rva + lightblocks::AddBumpedLight.size);
    Check(!lightblocks::Install(g_image), "installed");
    Check(lightblocks::g_lightPatch.Installed() && lightblocks::g_bumpedLightPatch.Installed() && lightblocks::g_stylePatch.Installed(), "all three functions are replaced");
    Random random(13);
    Scene scene(random, 9, 7);
    const Blocklights before = SaveBlocks();
    bool answers[2] = {};
    for (const bool bumped : { false, true })
    {
        LoadBlocks(before);
        RunLight(scene, bumped, Shipped<lightblocks::AddLightFn>(lightblocks::AddLight), Shipped<lightblocks::AddBumpedLightFn>(lightblocks::AddBumpedLight), answers[0]);
        const Blocklights patched = SaveBlocks();
        LoadBlocks(before);
        RunLight(scene, bumped, lightblocks::g_shippedAddLight, lightblocks::g_shippedAddBumpedLight, answers[1]);
        Check(answers[0] == answers[1] && SameNumbers(patched.data(), Blocks(), patched.size()), "the shipped functions stay callable");
    }
    Check(!lightblocks::Remove(), "removed");
    Check(!memcmp(code.data(), g_image + lightblocks::AddStyle.rva, code.size()), "the engine's code is back");
    g_image[lightblocks::AddBumpedLight.rva + 0x100] ^= 1;
    Check(lightblocks::Install(g_image) != nullptr, "another build is refused");
    g_image[lightblocks::AddBumpedLight.rva + 0x100] ^= 1;
    Check(!memcmp(code.data(), g_image + lightblocks::AddStyle.rva, code.size()), "and left as it is");
}

double Microseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(now.QuadPart) * 1e6 / static_cast<double>(frequency.QuadPart);
}

void Bench()
{
    const auto time = [](auto&& run)
    {
        constexpr int Runs = 2000;
        double best = 1e9;
        for (int pass = 0; pass < 5; pass++)
        {
            const double start = Microseconds();
            for (int i = 0; i < Runs; i++) run();
            best = std::min(best, (Microseconds() - start) / Runs);
        }
        return best;
    };
    const auto print = [](const char* what, int size, double before, double after)
    { std::printf("  %s, %d x %d: %.2f us, now %.2f (%.0f%% less)\n", what, size, size, before, after, 100.0 * (before - after) / before); };
    for (const int size : { 5, 9, 17, 33 })
    {
        Random random(14);
        Scene scene(random, size, size);
        // A light over the middle of an even surface with 16 units to a texel, which reaches most of it.
        for (int axis = 0; axis < 2; axis++)
        {
            float* const vector = &At<float>(scene.texinfo, lightmarks::texinfo::LightmapVectors) + 4 * axis;
            for (int i = 0; i < 4; i++) vector[i] = i == axis ? 1.0f / 16.0f : 0.0f;
            At<int16_t>(scene.record, lightmarks::lighting::Minimum + 2 * static_cast<size_t>(axis)) = 0;
            scene.origin[axis] = static_cast<float>(size) * 8.0f;
        }
        At<float>(scene.texinfo, lightblocks::UnitsPerLuxel) = 16.0f;
        At<float>(scene.light, lightblocks::LightOuterAngle) = 0.0f;
        scene.distanceSquared = 40.0f * 40.0f;
        scene.radiusSquared = 300.0f * 300.0f;
        LoadBlocks(Blocklights(lightblocks::Images * BlockFloats, 0.0f));
        bool answer;
        for (const bool bumped : { false, true })
        {
            const double before = time([&] { RunLight(scene, bumped, Shipped<lightblocks::AddLightFn>(lightblocks::AddLight), Shipped<lightblocks::AddBumpedLightFn>(lightblocks::AddBumpedLight), answer); });
            const double after = time([&] { RunLight(scene, bumped, &lightblocks::AddLightRewritten, &lightblocks::AddBumpedLightRewritten, answer); });
            print(bumped ? "light, bumped" : "light", size, before, after);
        }
        const std::vector<uint8_t> samples(static_cast<size_t>(size * size) * 16, 77);
        const double before = time([&] { Shipped<lightblocks::AddStyleFn>(lightblocks::AddStyle)(samples.data(), size * size, 0.5f); });
        const double after = time([&] { lightblocks::AddStyleRewritten(samples.data(), size * size, 0.5f); });
        print("style", size, before, after);
    }
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("lightblocks: engine.dll not loaded\nFAILED\n"); return 1; }
    lightblocks::g_engine = reinterpret_cast<char*>(g_image);
    DWORD old;
    VirtualProtect(g_image + lightblocks::AddStyle.rva, lightblocks::AddBumpedLight.rva + lightblocks::AddBumpedLight.size - lightblocks::AddStyle.rva, PAGE_EXECUTE_READWRITE, &old);
    Random random(10);
    for (int style = 0; style < static_cast<int>(lightblocks::StyleCount); style++)
        (&At<int>(reinterpret_cast<char*>(g_image), lightblocks::RvaStyleValues))[style] = static_cast<int>(random() % 550);

    if (argc > 1 && !strcmp(argv[1], "bench")) Bench();
    else
    {
        TestLights(40000, &lightblocks::AddLightRewritten, &lightblocks::AddBumpedLightRewritten);
        TestStyles(1000, &lightblocks::AddStyleRewritten);
        TestPatches();
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("lightblocks: PASSED\n");
    return g_failures ? 1 : 0;
}
