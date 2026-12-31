// Offline test of treewalks.h with the installed engine.dll, which is mapped but not started, and the trees of the game's own maps, laid
// out in memory as Map_LoadModel leaves them, with the map's own visibility.
//
// The engine's two walks and the rewritten ones run from the same state: the leaves and surfaces handed on, their order, the marks of
// the surfaces and the water found must be the same. Views from random places, with areas that are closed or have a frustum of their own,
// nodes the engine calls inside or outside of the test, planes and nodes with NaNs, water in random leaves, and every console variable.
// Then the patches: the engine's own functions around the calls, a map load, and the way back.
// "bench" times both.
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

const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
const char* const MapFolder = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\";

int g_failures;
void Check(bool ok, const char* what)
{
    if (ok) return;
    std::printf("  FAIL: %s\n", what);
    g_failures++;
}

unsigned char* g_image;

template <class T> void Poke(size_t rva, const T& value) { enginepatch::WriteCode(g_image + rva, &value, sizeof value); }

template <class Function> void Replace(size_t rva, Function* target)
{
    unsigned char jump[enginepatch::AbsoluteJumpSize];
    enginepatch::WriteAbsoluteJump(jump, reinterpret_cast<const void*>(target));
    enginepatch::WriteCode(g_image + rva, jump, sizeof jump);
}

// ---- the map ----------------------------------------------------------------------------------------------------

namespace bsp
{
enum Lump { Planes = 1, Visibility = 4, Nodes = 5, Faces = 7, Leaves = 10, LeafFaces = 16, HdrFaces = 58 };
struct PlaneRecord { float normal[3], distance; int type; };
struct NodeRecord { int plane, children[2]; int16_t minimum[3], maximum[3]; uint16_t firstFace, faceCount; int16_t area, padding; };
struct LeafRecord { int contents; int16_t cluster, areaAndFlags, minimum[3], maximum[3]; uint16_t firstFace, faceCount, firstBrush, brushCount; int16_t water, padding; };
struct FaceRecord { uint16_t plane; uint8_t side, onNode; char rest[52]; };
static_assert(sizeof(PlaneRecord) == 20 && sizeof(NodeRecord) == 32 && sizeof(LeafRecord) == 32 && sizeof(FaceRecord) == 56);
}

constexpr int AreaCount = 256;

class World
{
public:
    bool Load(const std::string& path)
    {
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "rb")) return false;
        std::fseek(file, 0, SEEK_END);
        file_.resize(static_cast<size_t>(std::ftell(file)));
        std::rewind(file);
        const bool read = std::fread(file_.data(), 1, file_.size(), file) == file_.size();
        std::fclose(file);
        if (!read) return false;
        AddSurfaces();
        AddTree();
        Publish();
        return true;
    }

    char* Data() { return world_; }
    char* Root() { return nodes_.data(); }
    int Surfaces() const { return surfaceCount_; }
    int Nodes() const { return nodeCount_; }
    int Leaves() const { return leafCount_; }
    char* Node(int i) { return nodes_.data() + static_cast<size_t>(i) * tw::node::Size; }
    char* Leaf(int i) { return leaves_.data() + static_cast<size_t>(i) * tw::leaf::Size; }
    const bsp::LeafRecord& Record(int i) const { return leafRecords_[i]; }
    std::vector<bsp::PlaneRecord>& Planes() { return planes_; }

    int LeafAt(const float (&point)[3]) const
    {
        int index = 0;
        while (index >= 0)
        {
            const bsp::PlaneRecord& plane = planes_[static_cast<size_t>(nodeRecords_[index].plane)];
            const float along = point[0] * plane.normal[0] + point[1] * plane.normal[1] + point[2] * plane.normal[2];
            index = nodeRecords_[index].children[along < plane.distance];
        }
        return ~index;
    }

    // As R_MarkLeaves: the leaves of the clusters seen from `leaf`, and every node above them.
    void MarkVisible(int leaf, int frame)
    {
        const int* const header = reinterpret_cast<const int*>(visibility_);
        const size_t rowSize = static_cast<size_t>(header[0] + 7) / 8;
        std::vector<uint8_t> row;
        const int from = leafRecords_[leaf].cluster;
        if (from < 0) row.assign(rowSize, 0xFF);
        else
            for (const uint8_t* packed = reinterpret_cast<const uint8_t*>(visibility_ + header[1 + 2 * from]); row.size() < rowSize; packed++)
            {
                if (*packed) row.push_back(*packed);
                else row.insert(row.end(), *++packed, 0);
            }
        for (int i = 0; i < leafCount_; i++)
        {
            const int cluster = leafRecords_[i].cluster;
            if (cluster < 0 || !(row[static_cast<size_t>(cluster) / 8] >> cluster % 8 & 1)) continue;
            for (char* node = Leaf(i); node && At<int>(node, tw::node::VisFrame) != frame; node = At<char*>(node, tw::node::Parent))
                At<int>(node, tw::node::VisFrame) = frame;
        }
    }

private:
    template <class T> const T* Lump(int which, int& count) const
    {
        constexpr size_t Directory = 8, Entry = 16;
        const char* const entry = file_.data() + Directory + static_cast<size_t>(which) * Entry;
        count = At<int>(entry, 4) / static_cast<int>(sizeof(T));
        return reinterpret_cast<const T*>(file_.data() + At<int>(entry, 0));
    }

    char* Surface(int i) { return surfaces_.data() + static_cast<size_t>(i) * tw::surface::Size; }

    void AddSurfaces()
    {
        int count;
        const auto planes = Lump<bsp::PlaneRecord>(bsp::Planes, count);
        planes_.assign(planes, planes + count);
        auto faces = Lump<bsp::FaceRecord>(bsp::HdrFaces, surfaceCount_);
        if (!surfaceCount_) faces = Lump<bsp::FaceRecord>(bsp::Faces, surfaceCount_);
        surfaces_.resize(static_cast<size_t>(surfaceCount_) * tw::surface::Size);
        for (int i = 0; i < surfaceCount_; i++)
        {
            const uint32_t twoSided = i % 29 ? 0 : tw::SeenFromBothSides | tw::LeafSeenFromBothSides;
            At<uint32_t>(Surface(i), tw::surface::Flags) = (faces[i].onNode ? tw::surface::OnNode : 0) | (faces[i].side ? tw::FacesBack : 0) | twoSided;
            At<const void*>(Surface(i), tw::surface::Plane) = &planes_[faces[i].plane];
        }
        const auto listed = Lump<uint16_t>(bsp::LeafFaces, count);
        for (int i = 0; i < count; i++) marks_.push_back(Surface(listed[i]));
    }

    template <class Record> static void SetBox(char* node, const Record& record)
    {
        for (size_t axis = 0; axis < 3; axis++)
        {
            At<float>(node, tw::node::Centre + 4 * axis) = 0.5f * static_cast<float>(record.minimum[axis] + record.maximum[axis]);
            At<float>(node, tw::node::Extents + 4 * axis) = 0.5f * static_cast<float>(record.maximum[axis] - record.minimum[axis]);
        }
    }

    void AddTree()
    {
        int visibilitySize;
        visibility_ = Lump<char>(bsp::Visibility, visibilitySize);
        nodeRecords_ = Lump<bsp::NodeRecord>(bsp::Nodes, nodeCount_);
        leafRecords_ = Lump<bsp::LeafRecord>(bsp::Leaves, leafCount_);
        nodes_.resize(static_cast<size_t>(nodeCount_) * tw::node::Size);
        leaves_.resize(static_cast<size_t>(leafCount_) * tw::leaf::Size);
        for (int i = 0; i < leafCount_; i++)
        {
            constexpr int AreaBits = 0x1FF;
            const bsp::LeafRecord& record = leafRecords_[i];
            char* const leaf = Leaf(i);
            At<int>(leaf, tw::node::Contents) = record.contents & INT_MAX;
            At<int16_t>(leaf, tw::node::Area) = static_cast<int16_t>(record.areaAndFlags & AreaBits);
            SetBox(leaf, record);
            At<int16_t>(leaf, tw::leaf::Water) = record.water;
            At<uint16_t>(leaf, tw::leaf::FirstMark) = record.firstFace;
            At<uint16_t>(leaf, tw::leaf::MarkCount) = record.faceCount;
            const auto first = marks_.begin() + record.firstFace;
            const auto onNode = [](const char* s) { return (At<uint32_t>(s, tw::surface::Flags) & tw::surface::OnNode) != 0; };
            At<int16_t>(leaf, tw::leaf::NodeMarkCount) = static_cast<int16_t>(std::stable_partition(first, first + record.faceCount, onNode) - first);
        }
        for (int i = 0; i < nodeCount_; i++)
        {
            const bsp::NodeRecord& record = nodeRecords_[i];
            char* const node = Node(i);
            At<int>(node, tw::node::Contents) = tw::PlainNode;
            At<int16_t>(node, tw::node::Area) = record.area;
            SetBox(node, record);
            At<const void*>(node, tw::node::Plane) = &planes_[static_cast<size_t>(record.plane)];
            At<uint16_t>(node, tw::node::FirstSurface) = record.firstFace;
            At<uint16_t>(node, tw::node::SurfaceCount) = record.faceCount;
            for (size_t side = 0; side < 2; side++)
            {
                const int index = record.children[side];
                char* const child = index >= 0 ? Node(index) : Leaf(~index);
                At<char*>(node, tw::node::Front + side * sizeof(char*)) = child;
                At<char*>(child, tw::node::Parent) = node;
            }
        }
    }

    void Publish()
    {
        At<int>(world_, tw::world::LeafCount) = leafCount_;
        At<char*>(world_, tw::world::Leaves) = leaves_.data();
        At<int>(world_, tw::world::NodeCount) = nodeCount_;
        At<char*>(world_, tw::world::Nodes) = nodes_.data();
        At<int>(world_, tw::world::SurfaceCount) = surfaceCount_;
        At<char*>(world_, tw::world::Surfaces) = surfaces_.data();
        At<char**>(world_, tw::world::MarkSurfaces) = marks_.data();
    }

    std::vector<char> file_, surfaces_, nodes_, leaves_;
    std::vector<bsp::PlaneRecord> planes_;
    std::vector<char*> marks_;
    const char* visibility_ = nullptr;
    const bsp::NodeRecord* nodeRecords_ = nullptr;
    const bsp::LeafRecord* leafRecords_ = nullptr;
    int surfaceCount_ = 0, nodeCount_ = 0, leafCount_ = 0;
    char world_[0x200] = {};
};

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

enum class Kind { Leaf, Displacements, Surface };
struct Step
{
    Kind kind;
    intptr_t what;
    bool operator==(const Step&) const = default;
};
std::vector<Step> g_steps;

void AddLeaf(char*, char* leaf) { g_steps.push_back({ Kind::Leaf, reinterpret_cast<intptr_t>(leaf) }); }
void AddDisplacements(char*, char* leaf) { g_steps.push_back({ Kind::Displacements, reinterpret_cast<intptr_t>(leaf) }); }
void AddSurface(char*, char* surface) { g_steps.push_back({ Kind::Surface, reinterpret_cast<intptr_t>(surface) }); }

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
        different += WalkList(tw::WalkWorld, world, list, planes) != expected;
        steps += expected.steps.size();

        const WaterResult water = FindWater(Shipped<tw::WaterFn>(tw::FindWater), world, scene);
        waterDifferent += FindWater(tw::SearchWater, world, scene) != water;
        found += !water.none;
    }
    std::printf("  %d views, %.0f steps each, water found in %d\n", views, static_cast<double>(steps) / views, found);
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
    const char* const why = tw::Install(g_image);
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
    for (const size_t rva : { tw::RvaAddLeaf, tw::RvaAddDisplacements, tw::RvaAddSurface }) Replace(rva, NoLeaf);
    for (const bool cold : { false, true })
    {
        Random random(5);
        SpreadWater(world, random, 500);
        Scene scene;
        WorldList list(world.Surfaces());
        std::vector<double> times[2][2];
        for (int view = 0; view < 300; view++)
        {
            scene.Move(world, random, true);
            for (int run = 0; run < 4; run++)
            {
                const int ours = (run + view) % 2;
                const auto measure = [&](int what, auto call)
                {
                    if (cold) EmptyCaches();
                    const double time = Microseconds(call);
                    if (cold || run >= 2) times[what][ours].push_back(time);   // else the first runs only fill the caches
                };
                measure(0, [&] { FindWater(ours ? tw::SearchWater : Shipped<tw::WaterFn>(tw::FindWater), world, scene); });
                list.Clear();
                measure(1, [&] { (ours ? tw::WalkWorld : Shipped<tw::WorldFn>(tw::WalkNodes))(list.bytes, world.Root(), tw::AllSides); });
            }
        }
        const char* const names[] = { "water in view", "world list" };
        for (int what = 0; what < 2; what++)
        {
            const double shipped = Median(times[what][0]), rewritten = Median(times[what][1]);
            std::printf("  %s, %s: %.1f us, now %.1f\n", cold ? "caches emptied" : "in the caches", names[what], shipped, rewritten);
        }
    }
}
}

int main(int argc, char** argv)
{
    // Mapped with its relocations, but without its imports and without running anything of it.
    g_image = reinterpret_cast<unsigned char*>(LoadLibraryExW(EnginePath, nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!g_image) { std::printf("treewalks: engine.dll not loaded\nFAILED\n"); return 1; }
    const bool bench = argc > 1 && !strcmp(argv[1], "bench");
    tw::g_engine = reinterpret_cast<char*>(g_image);
    Replace(tw::RvaAddLeaf, AddLeaf);
    Replace(tw::RvaAddDisplacements, AddDisplacements);
    Replace(tw::RvaAddSurface, AddSurface);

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
