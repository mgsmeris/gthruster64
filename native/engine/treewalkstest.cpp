// Offline test of treewalks.h with the installed engine.dll, which is mapped but not started, and the trees of the game's own maps, laid
// out in memory as Map_LoadModel leaves them, with the map's own visibility.
//
// The engine's three walks and the rewritten ones, alone and with the frame helpers, run from the same state: the leaves and surfaces handed on, their order, the marks of
// the surfaces and the water found must be the same. Views from random places, with areas that are closed or have a frustum of their own,
// nodes the engine calls inside or outside of the test, planes and nodes with NaNs, water in random leaves, and every console variable.
// Then the patches: the engine's own functions around the calls, a map load, and the way back.
// "bench" times both.
#include "testmap.h"
#include "testhelpers.h"
#include "treewalks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <string>

namespace
{
using treewalks::At;
namespace tw = treewalks;
using testmap::MapFolder;
using testmap::World;
constexpr int AreaCount = 256;
namespace bsp = testmap::bsp;

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;
const G64Core* g_helpers;

template <class T> void Poke(size_t rva, const T& value) { enginepatch::WriteCode(g_image + rva, &value, sizeof value); }

template <class Function> void Replace(size_t rva, Function* target)
{
    unsigned char jump[enginepatch::AbsoluteJumpSize];
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(target));
    enginepatch::WriteCode(g_image + rva, jump, sizeof jump);
}

// ---- the view ---------------------------------------------------------------------------------------------------

using Random = std::mt19937;
int Below(Random& random, int limit) { return static_cast<int>(random() % static_cast<unsigned>(limit)); }
float Between(Random& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 100001) / 100000.0f; }

struct Frustum { char bytes[tw::frustum::Size]; };

Frustum LookingAt(const float (&eye)[3], float yaw, float pitch, float halfWidth, float halfHeight)
{
    const float forward[3] = { cosf(pitch) * cosf(yaw), cosf(pitch) * sinf(yaw), -sinf(pitch) };
    const float right[3] = { sinf(yaw), -cosf(yaw), 0.0f };
    const float up[3] = { sinf(pitch) * cosf(yaw), sinf(pitch) * sinf(yaw), cosf(pitch) };
    Frustum made = {};
    for (size_t side = 0; side < 4; side++)
    {
        const float* const across = side < 2 ? right : up;
        const float angle = side < 2 ? halfWidth : halfHeight, sign = side % 2 ? 1.0f : -1.0f;
        float distance = 0.0f;
        for (size_t axis = 0; axis < 3; axis++)
        {
            const float normal = forward[axis] * sinf(angle) + sign * across[axis] * cosf(angle);
            distance += normal * eye[axis];
            At<float>(made.bytes, side * tw::plane::Size + 4 * axis) = normal;
            At<float>(made.bytes, tw::frustum::AbsoluteNormals + 12 * side + 4 * axis) = fabsf(normal);
        }
        At<float>(made.bytes, side * tw::plane::Size + tw::plane::Distance) = distance;
    }
    return made;
}

struct Scene
{
    float eye[3];
    Frustum view;
    std::vector<Frustum> areas = std::vector<Frustum>(AreaCount);
    uint8_t areaBits[AreaCount / 8];
    int frame = 0;

    // Somewhere in the map. `plain`: every area is open and seen through the view's own frustum.
    void Move(World& world, Random& random, bool plain)
    {
        int leaf;
        do leaf = Below(random, world.Leaves());
        while (world.Record(leaf).contents & tw::Solid || world.Record(leaf).cluster < 0);
        for (int axis = 0; axis < 3; axis++) eye[axis] = Between(random, world.Record(leaf).minimum[axis], world.Record(leaf).maximum[axis]);
        world.MarkVisible(world.LeafAt(eye), ++frame);

        const float yaw = Between(random, -3.14f, 3.14f), pitch = Between(random, -0.6f, 0.6f);
        view = LookingAt(eye, yaw, pitch, 0.78f, 0.51f);
        for (Frustum& area : areas) area = plain || random() % 2 ? view : LookingAt(eye, yaw + Between(random, -0.4f, 0.4f), pitch, Between(random, 0.1f, 0.78f), 0.3f);
        for (uint8_t& bits : areaBits) bits = plain || random() % 3 ? 0xFF : static_cast<uint8_t>(random());

        Poke(tw::RvaVisFrame, frame);
        Poke(tw::RvaEye, eye);
        Poke(tw::RvaViewFrustum, view);
        Poke(tw::RvaAreaFrustums, areas.data());
        Poke(tw::RvaAreaBits, areaBits);
        Poke(tw::RvaNoAreaFrustums, !plain && random() % 5 == 0);
        Poke(tw::RvaOnlyLeaf, !plain && random() % 9 == 0 ? leaf : -1);
        Poke(tw::RvaMarkSurfaces, plain || random() % 9 != 0);
        Poke(tw::RvaDrawLeafSurfaces, plain || random() % 9 != 0);
    }
};

// ---- what the walks hand on ---------------------------------------------------------------------------------------

enum class Added { Leaf, Displacements, Surface, Depth };
struct Step
{
    Added kind;
    intptr_t what;
    uint32_t group = 0;
    int sortId = 0;
    bool operator==(const Step&) const = default;
};
std::vector<Step> g_steps;

void AddLeaf(char*, char* leaf) { g_steps.push_back({ Added::Leaf, reinterpret_cast<intptr_t>(leaf) }); }
void AddDisplacements(char*, char* leaf) { g_steps.push_back({ Added::Displacements, reinterpret_cast<intptr_t>(leaf) }); }
void AddToGroup(char* groups, char* surface, uint32_t group, int sortId)
{
    g_steps.push_back({ Added::Depth, reinterpret_cast<intptr_t>(groups) ^ reinterpret_cast<intptr_t>(surface), group, sortId });
}
constexpr int SortIds = 40;
struct Materials
{
    const void* methods[tw::SlotSortIdCount / sizeof(void*) + 1] = {};
    const void* const* table = methods;
    Materials() { methods[tw::SlotSortIdCount / sizeof(void*)] = reinterpret_cast<const void*>(+[](char*) { return SortIds; }); }
} g_materials;
void AddSurface(char*, char* surface) { g_steps.push_back({ Added::Surface, reinterpret_cast<intptr_t>(surface) }); }

struct WorldList
{
    explicit WorldList(int surfaces) : seen(static_cast<size_t>(surfaces) / 32 + 1)
    {
        At<uint16_t>(bytes, tw::list::SeenCount) = static_cast<uint16_t>(surfaces);
        At<uint32_t*>(bytes, tw::list::SeenSurfaces) = seen.data();
    }
    void Clear() { std::fill(seen.begin(), seen.end(), 0u); }

    char bytes[0x600] = {};
    std::vector<uint32_t> seen;
};

template <class Function> Function* Shipped(const enginepatch::FunctionSite& site) { return reinterpret_cast<Function*>(g_image + site.rva); }

struct WorldResult
{
    std::vector<Step> steps;
    std::vector<uint32_t> seen;
    bool operator==(const WorldResult&) const = default;
};
WorldResult WalkList(tw::WorldFn* walk, World& world, WorldList& list, int planes)
{
    g_steps.clear();
    list.Clear();
    walk(list.bytes, world.Root(), planes);
    return { g_steps, list.seen };
}

struct WaterResult
{
    bool none;
    int water, leaf;
    bool operator==(const WaterResult&) const = default;
};
WaterResult FindWater(tw::WaterFn* find, World& world, const Scene& scene)
{
    tw::WaterQuery query = { { scene.eye[0], scene.eye[1], scene.eye[2] }, tw::NoWater, -1 };
    const bool none = find(&query, world.Root());
    return { none, query.water, query.leaf };
}

// ---- tests --------------------------------------------------------------------------------------------------------

// Water in about one leaf of `every`.
void SpreadWater(World& world, Random& random, int every)
{
    for (int i = 0; i < world.Leaves(); i++)
    {
        const bool water = every && Below(random, every) == 0;
        At<int16_t>(world.Leaf(i), tw::leaf::Water) = water ? static_cast<int16_t>(Below(random, 5)) : static_cast<int16_t>(tw::NoWater);
        int& contents = At<int>(world.Leaf(i), tw::node::Contents);
        contents &= ~tw::WaterNotDrawn;
        if (water && random() % 4 == 0) contents |= tw::WaterNotDrawn;
    }
    tw::g_waterWorld = nullptr;   // as a map load does
}

void TestViews(World& world, int views)
{
    Random random(1);
    Scene scene;
    WorldList list(world.Surfaces());
    size_t steps = 0;
    int found = 0, different = 0, waterDifferent = 0;
    for (int i = 0; i < views; i++)
    {
        constexpr int Rarity[] = { 0, 2000, 200, 20 };
        if (i % 50 == 0) SpreadWater(world, random, Rarity[i / 50 % 4]);
        scene.Move(world, random, i % 3 == 0);
        constexpr int Starts[] = { tw::AllSides, tw::AllSides, tw::AllSides, tw::Inside, 0, 5 };
        const int planes = Starts[random() % std::size(Starts)];
        const WorldResult expected = WalkList(Shipped<tw::WorldFn>(tw::WalkNodes), world, list, planes);
        const WorldResult expectedDepth = WalkList(Shipped<tw::WorldFn>(tw::WalkDepthNodes), world, list, planes);
        for (const G64Core* const core : { static_cast<const G64Core*>(nullptr), g_helpers })
        {
            const testhelpers::Frame frame(g_helpers);
            tw::g_core = core;
            // The second time the size of the first decides whether the helpers are asked.
            for (int time = 0; time < 2; time++)
            {
                different += WalkList(tw::WalkWorld, world, list, planes) != expected;
                different += WalkList(tw::WalkWorldDepth, world, list, planes) != expectedDepth;
            }
        }
        steps += expected.steps.size();

        const WaterResult water = FindWater(Shipped<tw::WaterFn>(tw::FindWater), world, scene);
        waterDifferent += FindWater(tw::SearchWater, world, scene) != water;
        found += !water.none;
    }
    G64TeamStats team{};
    g_helpers->TeamRead(&team);
    std::printf("  %d views, %.0f steps each, water found in %d; %llu loops so far, %llu with a helper\n", views, static_cast<double>(steps) / views, found,
                static_cast<unsigned long long>(team.loops), static_cast<unsigned long long>(team.helped));
    Check(steps > 0 && found > 0 && found < views, "the views see the map, and water in some");
    Check(!different, "the world lists are the same");
    Check(!waterDifferent, "the same water is found");
    SpreadWater(world, random, 0);
}

// Nodes and planes no map has, but the engine's comparisons define an outcome for.
void TestOddTrees(World& world)
{
    constexpr float NaN = std::numeric_limits<float>::quiet_NaN();
    Random random(3);
    for (int i = 0; i < world.Nodes() / 20; i++)
    {
        constexpr int Contents[] = { tw::InsideNode, -3, tw::PlainNode };
        char* const node = world.Node(Below(random, world.Nodes()));
        At<int>(node, tw::node::Contents) = Contents[random() % std::size(Contents)];
        if (random() % 4 == 0) At<float>(node, tw::node::Centre + 4 * (random() % 3)) = NaN;
        if (random() % 4 == 0) At<uint16_t>(node, tw::node::FirstSurface) = 0xFFFF;   // read as the first surface
    }
    for (size_t i = 0; i < world.Planes().size(); i += 40)
    {
        bsp::PlaneRecord& plane = world.Planes()[i];
        if (random() % 2) plane.distance = NaN;
        else plane.type = 3 + Below(random, 3);
    }
    TestViews(world, 400);
}

int g_leafLoads;
void CountLeafLoad() { g_leafLoads++; }

void TestPatches(World& world)
{
    // What GetVisibleWater needs of a running game: a profiler that is off, console variables, nothing of the areas.
    static char profile[0x1100], variable[0x100], model[0x100];
    constexpr size_t WaterCount = 0x20;
    At<int>(world.Data(), WaterCount) = -1;   // there is water, but no index is in range: nothing of its material is read
    At<char*>(model, lightmarks::model::World) = world.Data();
    constexpr size_t RvaProfile = 0x398C58, RvaSpewVariable = 0x7E20D8, RvaWorldModel = 0x8ABBC0, RvaSetupAreas = 0x137650, RvaLeafTreeNodes = 0x898CC8;
    Poke(RvaProfile, &profile[0]);
    Poke(RvaSpewVariable, &variable[0]);
    Poke(RvaWorldModel, &model[0]);
    Poke(RvaSetupAreas, static_cast<unsigned char>(0xC3));
    Poke(RvaLeafTreeNodes, 0);   // every point is in the first leaf
    constexpr int TestsWater = 0x100;

    const auto waterOf = [&](const Scene& scene)
    {
        struct { int water, leaf; bool eyeInWater; float distance, height; void* material; } info = {};
        static_assert(sizeof info >= 0x20);
        At<int>(world.Leaf(0), tw::node::Contents) |= TestsWater;
        At<int16_t>(world.Leaf(0), tw::leaf::Water) = tw::NoWater;
        reinterpret_cast<void (*)(const float*, void*)>(g_image + tw::GetVisibleWater.rva)(scene.eye, &info);
        return std::pair(info.water, info.leaf);
    };
    // The displacement and leaf functions are the recorders by now; the hashes cover none of them.
    unsigned char before[std::size(tw::g_calls)][5];
    for (size_t i = 0; i < std::size(before); i++) memcpy(before[i], g_image + tw::g_calls[i].rva, 5);

    Random random(4);
    std::vector<Scene> scenes(60);
    std::vector<std::pair<int, int>> water;
    SpreadWater(world, random, 300);
    int frame = 1 << 20;
    const auto show = [&](Scene& scene, unsigned seed) { Random same(seed); scene.frame = frame++; scene.Move(world, same, true); };
    for (size_t i = 0; i < scenes.size(); i++)
    {
        show(scenes[i], static_cast<unsigned>(i));
        water.push_back(waterOf(scenes[i]));
    }
    // The functions with bytes changed above get them back for the check of the build.
    Poke(RvaSetupAreas, static_cast<unsigned char>(0x48));
    const char* const why = tw::Install(g_image, g_helpers);
    if (why) std::printf("  %s\n", why);
    Check(!why && tw::Installed(), "the patches are installed");
    Check(tw::Install(g_image) != nullptr, "a second installation is refused");
    if (why) return;
    Poke(RvaSetupAreas, static_cast<unsigned char>(0xC3));
    tw::g_report = {};
    for (size_t i = 0; i < scenes.size(); i++)
    {
        show(scenes[i], static_cast<unsigned>(i));
        Check(waterOf(scenes[i]) == water[i], "the patched search for water answers the same");
    }
    Check(tw::g_report.searches == scenes.size(), "every search for water went through the rewrite");

    // Another map in the same memory: the call in Map_LoadModel lists the water again.
    Replace(lightmarks::LoadLeaves.rva, CountLeafLoad);
    int callOffset;
    memcpy(&callOffset, g_image + tw::RvaLoadLeavesCall + 1, sizeof callOffset);
    const auto loadLeaves = reinterpret_cast<tw::LoadLeavesFn*>(g_image + tw::RvaLoadLeavesCall + 5 + callOffset);
    for (int i = 0; i < world.Leaves(); i++) At<int16_t>(world.Leaf(i), tw::leaf::Water) = tw::NoWater;
    loadLeaves();
    Check(g_leafLoads == 1, "the shipped load of the leaves is called");
    waterOf(scenes[0]);
    Check(tw::g_waterLeaves.empty(), "a new map's water is listed");

    Check(!tw::Remove() && !tw::Installed(), "the patches are removed");
    for (size_t i = 0; i < std::size(before); i++) Check(!memcmp(before[i], g_image + tw::g_calls[i].rva, 5), "the shipped calls are back");
}

// ---- times --------------------------------------------------------------------------------------------------------

std::vector<char> g_otherMemory(64 << 20);
void EmptyCaches()
{
    for (size_t i = 0; i < g_otherMemory.size(); i += 64) g_otherMemory[i]++;
}

double Median(std::vector<double>& times)
{
    std::nth_element(times.begin(), times.begin() + times.size() / 2, times.end());
    return times[times.size() / 2];
}

template <class Call> double Microseconds(Call call)
{
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    call();
    QueryPerformanceCounter(&end);
    return 1e6 * static_cast<double>(end.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart);
}

void NoLeaf(char*, char*) {}

void Bench(World& world)
{
    // The time is that of the walks alone.
    for (const size_t rva : { tw::RvaAddLeaf, tw::RvaAddDisplacements, tw::RvaAddSurface, tw::RvaAddToGroup }) Replace(rva, NoLeaf);
    enum Walk { WaterInView, WorldInView, DepthList, Walks };
    enum Way { Engine, Rewritten, WithHelpers, Ways };
    const char* const names[Walks] = { "water in view", "world list", "depth list" };
    for (const bool cold : { false, true })
    {
        Random random(5);
        SpreadWater(world, random, 500);
        Scene scene;
        WorldList list(world.Surfaces());
        std::vector<double> times[Walks][Ways];
        for (int view = 0; view < 200; view++)
        {
            scene.Move(world, random, true);
            for (int run = 0; run < 2 * Ways; run++)
            {
                const Way way = static_cast<Way>((run + view) % Ways);
                tw::g_core = way == WithHelpers ? g_helpers : nullptr;
                const auto measure = [&](Walk what, auto call)
                {
                    list.Clear();
                    if (cold) EmptyCaches();
                    const testhelpers::Frame frame(g_helpers);
                    const double time = Microseconds(call);
                    if (cold || run >= Ways) times[what][way].push_back(time);   // else the first runs only fill the caches
                };
                measure(WaterInView, [&] { FindWater(way == Engine ? Shipped<tw::WaterFn>(tw::FindWater) : tw::SearchWater, world, scene); });
                measure(WorldInView, [&] { (way == Engine ? Shipped<tw::WorldFn>(tw::WalkNodes) : tw::WalkWorld)(list.bytes, world.Root(), tw::AllSides); });
                measure(DepthList, [&] { (way == Engine ? Shipped<tw::WorldFn>(tw::WalkDepthNodes) : tw::WalkWorldDepth)(list.bytes, world.Root(), tw::AllSides); });
            }
        }
        for (int what = 0; what < Walks; what++)
            std::printf("  %s, %s: %.1f us, now %.1f, with helpers %.1f\n", cold ? "caches emptied" : "in the caches", names[what], Median(times[what][Engine]),
                        Median(times[what][Rewritten]), Median(times[what][WithHelpers]));
    }
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("treewalks: engine.dll not loaded\nFAILED\n"); return 1; }
    g_helpers = testhelpers::Start();
    if (!g_helpers) { std::printf("treewalks: gthruster64_core.dll is not beside the test\nFAILED\n"); return 1; }
    const bool bench = argc > 1 && !strcmp(argv[1], "bench");
    tw::g_engine = reinterpret_cast<char*>(g_image);
    Replace(tw::RvaAddLeaf, AddLeaf);
    Replace(tw::RvaAddDisplacements, AddDisplacements);
    Replace(tw::RvaAddSurface, AddSurface);
    Replace(tw::RvaAddToGroup, AddToGroup);
    Poke(tw::RvaMaterials, &g_materials.table);

    bool patchesTested = false;
    for (const char* const map : { "gm_construct", "gm_flatgrass" })
    {
        World world;
        if (!world.Load(std::string(MapFolder) + map + ".bsp")) { Check(false, "the map can be read"); continue; }
        std::printf("%s: %d nodes, %d leaves, %d surfaces\n", map, world.Nodes(), world.Leaves(), world.Surfaces());
        Poke(lightmarks::RvaWorld, world.Data());
        tw::g_waterWorld = nullptr;
        if (bench) { Bench(world); continue; }
        TestViews(world, 1000);
        if (!patchesTested) TestPatches(world);
        else TestOddTrees(world);
        patchesTested = true;
    }
    if (g_failures) std::printf("FAILED (%d)\n", g_failures);
    else std::printf("treewalks: PASSED\n");
    return g_failures ? 1 : 0;
}
